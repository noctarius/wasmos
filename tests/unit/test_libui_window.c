/* Host unit test for a libui window's faces and canvases.
 *
 * A window has its own font (Roboto at 14 px) and draws in any number of other
 * faces besides: each component may name a FONT_ID_* and a size, each part
 * inherited from its parent when unset, so a monospaced grid and a
 * proportional tab strip share one window. A component that ends up at the
 * window's own font draws in it without a second face. One face record exists
 * per (font, size); it is opened only once the window's own font is open,
 * then its metrics are fetched, and only then is text drawn in it -- until
 * then a draw counts a missing run. Text in two faces is two runs in the
 * cache. A face the font service refuses draws in the window's own font.
 *
 * A CANVAS is painted by the application: its paint callback gets the
 * canvas's bounds and a clip narrowed to them, so nothing it draws lands
 * outside the canvas. A canvas has keyboard focus when it is clicked or given
 * focus, and then receives keys with the modifiers held; a kind that takes no
 * keys cannot be given focus, and focus can be cleared. A click where nothing
 * takes keys clears focus, or gives it to the window's default focus when one
 * is named.
 *
 * libui (src/libui/src) is compiled straight into this binary. The transport
 * is faked: every send is recorded and none is answered, so the window never
 * advances on its own and a case drives the step it checks. */
#include <stdio.h>
#include <string.h>

#include "test_shuffle.h"

#include "wasmos/libui.h"

static int g_failures;
static int g_checks;

static void expect(int cond, const char* what) {
    g_checks++;
    if (!cond) {
        g_failures++;
        printf("[fail] %s\n", what);
    }
}

/* ---- the faked transport --------------------------------------------------- */

typedef struct {
    int32_t dest;
    int32_t type;
    int32_t a0;
    int32_t a1;
    int32_t a2;
} sent_t;

#define SENT_MAX 32
static sent_t g_sent[SENT_MAX];
static int g_sent_count;
/* The next g_refusals sends of g_refuse_type are refused with g_refuse_rc and
 * not recorded, as the kernel refuses a send to a full queue (WASMOS_FULL). */
static int32_t g_refuse_type;
static int32_t g_refuse_rc;
static int g_refusals;

int32_t wasmos_ipc_send(int32_t dest, int32_t src, int32_t type, int32_t request_id, int32_t a0,
                        int32_t a1, int32_t a2, int32_t a3) {
    (void)src;
    (void)request_id;
    (void)a3;
    if (g_refusals > 0 && type == g_refuse_type) {
        g_refusals--;
        return g_refuse_rc;
    }
    if (g_sent_count < SENT_MAX) {
        g_sent[g_sent_count].dest = dest;
        g_sent[g_sent_count].type = type;
        g_sent[g_sent_count].a0 = a0;
        g_sent[g_sent_count].a1 = a1;
        g_sent[g_sent_count].a2 = a2;
        g_sent_count++;
    }
    return 0;
}
int32_t wasmos_ipc_create_endpoint(void) {
    return 7;
}
/* The scheduler's tick, which a frame held for missing text is timed by. */
static int32_t g_ticks = 1000;
int32_t wasmos_sched_ticks(void) {
    return g_ticks;
}
int32_t wasmos_ipc_drain(int32_t endpoint) {
    (void)endpoint;
    return 0;
}
int32_t wasmos_ipc_last_field(int32_t field) {
    (void)field;
    return -1;
}
int32_t wasmos_ipc_peer_await(int32_t waiter, int32_t awaited) {
    (void)waiter;
    (void)awaited;
    return 0;
}
int32_t wasmos_ipc_select_create(void) {
    return -1;
}
int32_t wasmos_ipc_select_add(int32_t s, int32_t e) {
    (void)s;
    (void)e;
    return -1;
}
int32_t wasmos_ipc_select_destroy(int32_t s) {
    (void)s;
    return -1;
}
/* Whether a surface can be had: off, every acquire fails; on, the ids and a
 * mapping offset are made up (nothing in these tests draws into it). */
static int g_xfer_ok;
int32_t wasmos_xfer_buffer_acquire(int32_t n) {
    (void)n;
    return g_xfer_ok ? 7 : -1;
}
int32_t wasmos_xfer_buffer_borrow(int32_t e, int32_t b, int32_t f) {
    (void)e;
    (void)b;
    (void)f;
    return g_xfer_ok ? 8 : -1;
}
int32_t wasmos_xfer_buffer_map(int32_t b) {
    (void)b;
    return g_xfer_ok ? 0x1000 : -1;
}
int32_t wasmos_xfer_buffer_unmap(int32_t b) {
    (void)b;
    return -1;
}
static int g_releases;
int32_t wasmos_xfer_buffer_read(int32_t b, void* dst, int32_t len, int32_t off) {
    (void)b;
    (void)dst;
    (void)len;
    (void)off;
    return -1;
}
int32_t wasmos_xfer_buffer_release(int32_t b) {
    (void)b;
    g_releases++;
    return -1;
}
/* The service watches ui_open() starts; none ever binds here. */
int32_t wasmos_sys_svc_watch_set_init(wasmos_sys_svc_watch_set_t* set,
                                      wasmos_sys_event_loop_t* loop, int32_t proc_endpoint) {
    (void)set;
    (void)loop;
    (void)proc_endpoint;
    return 0;
}
int32_t wasmos_sys_svc_watch_start(wasmos_sys_svc_watch_set_t* set, wasmos_sys_svc_watch_t* watch,
                                   const char* name, int32_t timeout_ms,
                                   wasmos_sys_svc_bind_fn on_bind, wasmos_sys_svc_fail_fn on_fail,
                                   void* user) {
    (void)set;
    (void)watch;
    (void)name;
    (void)timeout_ms;
    (void)on_bind;
    (void)on_fail;
    (void)user;
    return 0;
}
void wasmos_sys_svc_watch_stop(wasmos_sys_svc_watch_t* watch) {
    (void)watch;
}
/* A window announces its process ready only once it is READY (after the
 * font's metrics); counted so the cases can tell no step before that does. */
static int g_notify_ready_calls;
int32_t wasmos_proc_notify_ready(void) {
    g_notify_ready_calls++;
    return 0;
}

/* ---- the window under test ------------------------------------------------- */

#define PROC_EP 3
#define FONT_EP 11
#define WINDOW_FONT 40
static ui_context_t g_ctx;

/* A window whose own font is open: what ui_open() reaches before READY. */
static void open_window(void) {
    memset(g_sent, 0, sizeof(g_sent));
    g_sent_count = 0;
    g_notify_ready_calls = 0;
    expect(ui_open(&g_ctx, PROC_EP, 320, 200, NULL, NULL) == 0, "the window starts opening");
    g_ctx.font_endpoint = FONT_EP;
    g_ctx.font_handle = WINDOW_FONT;
    g_ctx.font_ascent = 11;
}

static int count_sent(int32_t type) {
    int n = 0;
    for (int i = 0; i < g_sent_count; ++i) {
        n += g_sent[i].type == type;
    }
    return n;
}

static const sent_t* last_sent(int32_t type) {
    for (int i = g_sent_count - 1; i >= 0; --i) {
        if (g_sent[i].type == type) {
            return &g_sent[i];
        }
    }
    return NULL;
}

static wasmos_ipc_message_t reply(int32_t arg0, int32_t arg1) {
    wasmos_ipc_message_t m;
    memset(&m, 0, sizeof(m));
    m.type = FONT_IPC_RESP;
    m.arg0 = arg0;
    m.arg1 = arg1;
    return m;
}

/* Answer `face`'s OPEN_FONT with `handle` and its GET_METRICS with `ascent`. */
static void open_face(ui_font_face_t* face, int32_t handle, int32_t ascent) {
    wasmos_ipc_message_t opened = reply(WASMOS_ERR_NONE, handle);
    ui_font_face_on_open(face, &opened);
    wasmos_ipc_message_t metrics = reply(WASMOS_ERR_NONE, ascent);
    ui_font_face_on_metrics(face, &metrics);
}

static int32_t make_child(int32_t parent) {
    const int32_t id = ui_component_create_label(&g_ctx);
    expect(id > 0 && ui_component_append_child(&g_ctx, parent, id) == 0, "a child is added");
    return id;
}

static const ui_font_face_t* face_of(int32_t id) {
    return ui_component_face(&g_ctx, ui_component_by_id(&g_ctx, id));
}

/* How many cached runs hold `text`, and whether one of them is at `handle`. */
static int runs_of(const char* text, int32_t handle, int* at_handle) {
    int n = 0;
    *at_handle = 0;
    for (int32_t b = 0; b < UI_TEXT_BUCKETS; ++b) {
        for (ui_text_run_t* r = g_ctx.text.buckets[b]; r; r = r->hash_next) {
            if (strcmp(r->text, text) == 0) {
                n++;
                *at_handle |= r->handle == handle;
            }
        }
    }
    return n;
}

/* ---- cases ----------------------------------------------------------------- */

static void test_text_without_a_face_uses_the_window_font(void) {
    open_window();
    const int32_t label = make_child(g_ctx.root_id);
    expect(face_of(label) == NULL, "a component with no face is in the window's own font");
    expect(ui_face_px(&g_ctx, NULL) == 14 && ui_face_ascent(&g_ctx, NULL) == 11,
           "at its size and ascent");
    expect(ui_component_set_font(&g_ctx, label, FONT_ID_ROBOTO, 14) == 0 && face_of(label) == NULL,
           "naming the window's own font opens no second face");
    expect(count_sent(FONT_IPC_OPEN_FONT_REQ) == 0, "nothing is opened");
    ui_destroy(&g_ctx);
}

static void test_a_face_opens_after_the_window_font_then_fetches_its_metrics(void) {
    open_window();
    g_ctx.font_handle = 0;
    const int32_t grid = make_child(g_ctx.root_id);
    expect(ui_component_set_font(&g_ctx, grid, FONT_ID_ROBOTO_MONO, 16) == 0, "a mono face");
    ui_font_face_t* face = (ui_font_face_t*)face_of(grid);
    expect(face && face->font_id == FONT_ID_ROBOTO_MONO && face->px == 16, "is resolved");
    expect(count_sent(FONT_IPC_OPEN_FONT_REQ) == 0, "but not opened before the window's font");
    g_ctx.font_handle = WINDOW_FONT;
    ui_font_faces_open(&g_ctx);
    const sent_t* req = last_sent(FONT_IPC_OPEN_FONT_REQ);
    expect(req && req->dest == FONT_EP && req->a0 == FONT_ID_ROBOTO_MONO && req->a1 == 16,
           "then it is opened, naming its font and size");
    if (!face) {
        ui_destroy(&g_ctx);
        return;
    }
    wasmos_ipc_message_t opened = reply(WASMOS_ERR_NONE, 77);
    ui_font_face_on_open(face, &opened);
    const sent_t* metrics = last_sent(FONT_IPC_GET_METRICS_REQ);
    expect(metrics && metrics->a0 == 77, "its metrics are asked for with its handle");
    expect(face->state != UI_FACE_READY, "and it is not drawn in before they arrive");
    g_ctx.dirty = 0;
    wasmos_ipc_message_t m = reply(WASMOS_ERR_NONE, 13);
    ui_font_face_on_metrics(face, &m);
    expect(face->state == UI_FACE_READY && ui_face_ascent(&g_ctx, face) == 13 &&
               ui_face_px(&g_ctx, face) == 16,
           "then it is ready, with its own ascent and line height");
    expect(g_ctx.dirty == 1, "and the window repaints");
    expect(g_notify_ready_calls == 0, "a face does not announce the process ready");
    ui_destroy(&g_ctx);
}

static void test_a_face_is_inherited_part_by_part(void) {
    open_window();
    const int32_t panel = make_child(g_ctx.root_id);
    const int32_t inherits = make_child(panel);
    const int32_t bigger = make_child(panel);
    const int32_t serif = make_child(bigger);
    expect(ui_component_set_font(&g_ctx, panel, FONT_ID_ROBOTO_MONO, 16) == 0, "a mono panel");
    expect(face_of(inherits) == face_of(panel) && face_of(panel) != NULL,
           "a child without a face of its own uses its parent's, the same record");
    expect(ui_component_set_font(&g_ctx, bigger, 0, 24) == 0, "a child changes only the size");
    const ui_font_face_t* f = face_of(bigger);
    expect(f && f->font_id == FONT_ID_ROBOTO_MONO && f->px == 24, "keeping the parent's font");
    expect(ui_component_set_font(&g_ctx, serif, FONT_ID_NOTO_SERIF, 0) == 0,
           "a grandchild changes only the font");
    f = face_of(serif);
    expect(f && f->font_id == FONT_ID_NOTO_SERIF && f->px == 24, "keeping its parent's size");
    expect(face_of(g_ctx.root_id) == NULL, "the rest of the window is unchanged");
    expect(ui_component_set_font(&g_ctx, g_ctx.root_id, FONT_ID_ROBOTO_MONO, 0) == 0,
           "a face on the root");
    f = face_of(make_child(g_ctx.root_id));
    expect(f && f->font_id == FONT_ID_ROBOTO_MONO && f->px == 14, "is the whole window's");
    ui_destroy(&g_ctx);
}

static void test_one_face_per_font_and_size(void) {
    open_window();
    const int32_t a = make_child(g_ctx.root_id);
    const int32_t b = make_child(g_ctx.root_id);
    (void)ui_component_set_font(&g_ctx, a, FONT_ID_ROBOTO_MONO, 16);
    (void)ui_component_set_font(&g_ctx, b, FONT_ID_ROBOTO_MONO, 16);
    expect(face_of(a) == face_of(b) && face_of(a) == ui_font_face(&g_ctx, FONT_ID_ROBOTO_MONO, 16),
           "components naming the same face share one record");
    expect(count_sent(FONT_IPC_OPEN_FONT_REQ) == 1, "opened once");
    expect(ui_font_face(&g_ctx, 0, 16) == NULL &&
               ui_font_face(&g_ctx, FONT_ID_ROBOTO_MONO, 0) == NULL,
           "a face needs a font and a size");
    ui_destroy(&g_ctx);
}

static void test_text_in_two_faces_is_two_runs(void) {
    open_window();
    ui_font_face_t* mono = ui_font_face(&g_ctx, FONT_ID_ROBOTO_MONO, 14);
    expect(mono != NULL, "a mono face beside the window's font");
    if (!mono) {
        ui_destroy(&g_ctx);
        return;
    }
    g_ctx.text_misses = 0;
    expect(ui_text_ready_in(&g_ctx, mono, "ls") == NULL && g_ctx.text_misses == 1,
           "text in a face that is not open yet is a missing run");
    int at = 0;
    expect(runs_of("ls", 78, &at) == 0, "and nothing is queued for it");
    open_face(mono, 78, 11);
    (void)ui_text_ready_in(&g_ctx, mono, "ls");
    (void)ui_text_ready_in(&g_ctx, NULL, "ls");
    expect(runs_of("ls", 78, &at) == 2 && at, "the same text in two faces is two runs");
    expect(runs_of("ls", WINDOW_FONT, &at) == 2 && at, "one of them in the window's font");
    ui_destroy(&g_ctx);
}

static void test_a_refused_face_draws_in_the_window_font(void) {
    open_window();
    const int32_t grid = make_child(g_ctx.root_id);
    (void)ui_component_set_font(&g_ctx, grid, FONT_ID_ROBOTO_MONO, 16);
    ui_font_face_t* face = (ui_font_face_t*)face_of(grid);
    expect(face != NULL, "a mono face");
    if (!face) {
        ui_destroy(&g_ctx);
        return;
    }
    wasmos_ipc_message_t refused = reply(WASMOS_ERR_FONT_INVALID, 0);
    ui_font_face_on_open(face, &refused);
    expect(face->state == WASMOS_ERR_FONT_INVALID, "the service refused it");
    expect(ui_face_px(&g_ctx, face) == 14 && ui_face_ascent(&g_ctx, face) == 11,
           "its text is laid out in the window's font");
    (void)ui_text_ready_in(&g_ctx, face, "pwd");
    int at = 0;
    expect(runs_of("pwd", WINDOW_FONT, &at) == 1 && at, "and drawn in it");
    expect(count_sent(FONT_IPC_OPEN_FONT_REQ) == 1, "the face is not asked for again");
    ui_destroy(&g_ctx);
}

static void test_a_bad_face_is_refused(void) {
    open_window();
    const int32_t label = make_child(g_ctx.root_id);
    expect(ui_component_set_font(&g_ctx, 999, FONT_ID_ROBOTO_MONO, 16) == -1, "an unknown id");
    expect(ui_component_set_font(&g_ctx, label, -1, 16) == -1, "a negative font");
    expect(ui_component_set_font(&g_ctx, label, FONT_ID_ROBOTO_MONO, -1) == -1, "a negative size");
    expect(face_of(label) == NULL, "the component is unchanged");
    ui_destroy(&g_ctx);
}

/* ---- canvases ---------------------------------------------------------------- */

#define FB_W 64
#define FB_H 48
static uint32_t g_fb[FB_W * FB_H];

/* A window that can be drawn into: the opened window, a host framebuffer, and
 * the root laid over all of it. */
static void open_drawable_window(void) {
    open_window();
    memset(g_fb, 0, sizeof(g_fb));
    g_ctx.mapped_base = (uint8_t*)g_fb;
    g_ctx.width = FB_W;
    g_ctx.height = FB_H;
    g_ctx.window_id = 5;
    ui_component_t* root = ui_component_by_id(&g_ctx, g_ctx.root_id);
    root->bounds = (ui_rect_t){0, 0, FB_W, FB_H};
    root->bg_color = 0xFF000000u;
}

static void close_drawable_window(void) {
    g_ctx.mapped_base = NULL;
    ui_destroy(&g_ctx);
}

typedef struct {
    int painted;
    ui_rect_t bounds;
    ui_rect_t clip;
    int keys;
    uint32_t last_key;
    uint32_t last_flags;
    int32_t last_id;
} canvas_probe_t;

static void probe_paint(ui_context_t* ctx, int32_t id, ui_rect_t bounds, ui_rect_t clip,
                        void* user) {
    canvas_probe_t* p = (canvas_probe_t*)user;
    p->painted++;
    p->bounds = bounds;
    p->clip = clip;
    p->last_id = id;
    /* Asks for the whole window; only the canvas may change. */
    ui_canvas_fill(ctx, 0, 0, FB_W, FB_H, 0xFFFF0000u, clip);
}

static void probe_key(ui_context_t* ctx, int32_t id, uint32_t key, uint32_t flags, void* user) {
    (void)ctx;
    canvas_probe_t* p = (canvas_probe_t*)user;
    p->keys++;
    p->last_key = key;
    p->last_flags = flags;
    p->last_id = id;
}

static int32_t make_canvas(canvas_probe_t* probe, ui_rect_t bounds) {
    const int32_t id = ui_component_create_canvas(&g_ctx);
    expect(id > 0 && ui_component_append_child(&g_ctx, g_ctx.root_id, id) == 0, "a canvas");
    expect(ui_component_set_canvas(&g_ctx, id, probe_paint, probe_key, probe) == 0,
           "with the app's callbacks");
    ui_component_by_id(&g_ctx, id)->bounds = bounds;
    return id;
}

static gfx_event_record_t window_event(int32_t kind, int32_t a1, int32_t a2) {
    gfx_event_record_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.window_id = (uint32_t)g_ctx.window_id;
    ev.event_type = (uint32_t)kind;
    ev.arg1 = (uint32_t)a1;
    ev.arg2 = (uint32_t)a2;
    return ev;
}

/* A GFX_EVENT_KEY as the compositor writes it: the code point, the flags and
 * the scancode (gfx_ipc.h). */
static gfx_event_record_t key_event(uint32_t scancode, uint32_t code_point, uint32_t flags) {
    gfx_event_record_t ev = window_event(GFX_EVENT_KEY, (int32_t)code_point, (int32_t)flags);
    ev.arg3 = (int32_t)scancode;
    return ev;
}

static void test_a_canvas_paints_only_inside_itself(void) {
    canvas_probe_t probe;
    memset(&probe, 0, sizeof(probe));
    open_drawable_window();
    const int32_t canvas = make_canvas(&probe, (ui_rect_t){10, 8, 20, 12});
    const ui_component_t* c = ui_component_by_id(&g_ctx, canvas);
    expect(c->border_px == 0 && c->padding_px == 0, "a canvas has no border or padding");
    ui_render_component(&g_ctx, g_ctx.root_id);
    expect(probe.painted == 1 && probe.last_id == canvas, "its paint callback runs");
    expect(probe.bounds.x == 10 && probe.bounds.y == 8 && probe.bounds.w == 20 &&
               probe.bounds.h == 12,
           "with its bounds");
    expect(probe.clip.x == 10 && probe.clip.y == 8 && probe.clip.w == 20 && probe.clip.h == 12,
           "and a clip narrowed to them");
    expect(g_fb[8 * FB_W + 10] == 0xFFFF0000u, "its first pixel is painted");
    expect(g_fb[19 * FB_W + 29] == 0xFFFF0000u, "and its last");
    expect(g_fb[7 * FB_W + 10] != 0xFFFF0000u && g_fb[8 * FB_W + 30] != 0xFFFF0000u &&
               g_fb[20 * FB_W + 10] != 0xFFFF0000u && g_fb[8 * FB_W + 9] != 0xFFFF0000u,
           "nothing outside it is");
    expect(ui_component_set_canvas(&g_ctx, g_ctx.root_id, probe_paint, NULL, &probe) ==
               WASMOS_ERR_UI_WRONG_KIND,
           "only a canvas takes canvas callbacks");
    close_drawable_window();
}

static void test_a_blit_converts_and_stays_inside_the_clip(void) {
    /* A 3 x 2 RGBA image, rows 16 bytes apart (4 bytes of padding each), and
     * the same pixels in the surface's B, G, R, A order. */
    static const uint8_t rgba[2 * 16] = {
        0x10, 0x20, 0x30, 0xFF, 0x40, 0x50, 0x60, 0x80, 0x70, 0x80, 0x90,
        0x00, 0xEE, 0xEE, 0xEE, 0xEE, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06,
        0x07, 0x08, 0x09, 0x0A, 0x0B, 0x0C, 0xEE, 0xEE, 0xEE, 0xEE,
    };
    static const uint8_t bgra[2 * 12] = {
        0x30, 0x20, 0x10, 0xFF, 0x60, 0x50, 0x40, 0x80, 0x90, 0x80, 0x70, 0x00,
        0x03, 0x02, 0x01, 0x04, 0x07, 0x06, 0x05, 0x08, 0x0B, 0x0A, 0x09, 0x0C,
    };
    open_drawable_window();
    const ui_rect_t all = {0, 0, FB_W, FB_H};
    ui_canvas_blit(&g_ctx, 4, 5, 3, 2, rgba, 16, UI_PIXELS_RGBA8_PREMUL, all);
    expect(g_fb[5 * FB_W + 4] == 0xFF102030u && g_fb[5 * FB_W + 5] == 0x80405060u &&
               g_fb[5 * FB_W + 6] == 0x00708090u,
           "RGBA bytes land as 0xAARRGGBB, alpha kept and nothing blended");
    expect(g_fb[6 * FB_W + 4] == 0x04010203u && g_fb[6 * FB_W + 6] == 0x0C090A0Bu,
           "the second row is read one stride on");
    expect(g_fb[5 * FB_W + 7] == 0 && g_fb[5 * FB_W + 3] == 0 && g_fb[4 * FB_W + 4] == 0 &&
               g_fb[7 * FB_W + 4] == 0,
           "nothing around the image changes");

    memset(g_fb, 0, sizeof(g_fb));
    ui_canvas_blit(&g_ctx, 4, 5, 3, 2, bgra, 12, UI_PIXELS_BGRA8_PREMUL, all);
    expect(g_fb[5 * FB_W + 4] == 0xFF102030u && g_fb[6 * FB_W + 6] == 0x0C090A0Bu,
           "BGRA bytes are copied as they are");

    memset(g_fb, 0, sizeof(g_fb));
    ui_canvas_blit(&g_ctx, 4, 5, 3, 2, rgba, 16, UI_PIXELS_RGBA8_PREMUL, (ui_rect_t){5, 6, 10, 10});
    expect(g_fb[6 * FB_W + 5] == 0x08050607u && g_fb[6 * FB_W + 6] == 0x0C090A0Bu,
           "the clipped image keeps its pixels' places");
    expect(g_fb[5 * FB_W + 5] == 0 && g_fb[6 * FB_W + 4] == 0, "and nothing outside the clip");

    memset(g_fb, 0, sizeof(g_fb));
    ui_canvas_blit(&g_ctx, FB_W - 2, FB_H - 1, 3, 2, rgba, 16, UI_PIXELS_RGBA8_PREMUL, all);
    expect(g_fb[(FB_H - 1) * FB_W + FB_W - 2] == 0xFF102030u &&
               g_fb[(FB_H - 1) * FB_W + FB_W - 1] == 0x80405060u,
           "an image over the surface's corner is cut to it");
    ui_canvas_blit(&g_ctx, 0, 0, 3, 2, rgba, 16, 7u, all);
    expect(g_fb[0] == 0, "an unknown format draws nothing");
    close_drawable_window();
}

/* The canvas and focus calls are libui.wlp's API: each refusal is a packed code
 * (abi/errors.yaml), never a bare -1. */
static void test_the_canvas_calls_answer_packed_codes(void) {
    canvas_probe_t probe;
    memset(&probe, 0, sizeof(probe));
    open_drawable_window();
    const int32_t canvas = make_canvas(&probe, (ui_rect_t){0, 0, 16, 16});
    const int32_t label = ui_component_create_label(&g_ctx);
    const int32_t missing = 4096;
    expect(ui_component_set_canvas(NULL, canvas, probe_paint, NULL, &probe) == WASMOS_INVAL,
           "set_canvas: no context");
    expect(ui_component_set_canvas(&g_ctx, missing, probe_paint, NULL, &probe) ==
               WASMOS_ERR_UI_NO_COMPONENT,
           "set_canvas: no such component");
    expect(ui_component_set_canvas(&g_ctx, label, probe_paint, NULL, &probe) ==
               WASMOS_ERR_UI_WRONG_KIND,
           "set_canvas: not a canvas");
    expect(ui_component_set_canvas_wheel(NULL, canvas, NULL) == WASMOS_INVAL,
           "set_canvas_wheel: no context");
    expect(ui_component_set_canvas_wheel(&g_ctx, missing, NULL) == WASMOS_ERR_UI_NO_COMPONENT,
           "set_canvas_wheel: no such component");
    expect(ui_component_set_canvas_wheel(&g_ctx, label, NULL) == WASMOS_ERR_UI_WRONG_KIND,
           "set_canvas_wheel: not a canvas");
    expect(ui_component_set_canvas_pointer(NULL, canvas, NULL) == WASMOS_INVAL,
           "set_canvas_pointer: no context");
    expect(ui_component_set_canvas_pointer(&g_ctx, missing, NULL) == WASMOS_ERR_UI_NO_COMPONENT,
           "set_canvas_pointer: no such component");
    expect(ui_component_set_canvas_pointer(&g_ctx, label, NULL) == WASMOS_ERR_UI_WRONG_KIND,
           "set_canvas_pointer: not a canvas");
    expect(ui_component_focus(NULL, canvas) == WASMOS_INVAL, "focus: no context");
    expect(ui_component_focus(&g_ctx, missing) == WASMOS_ERR_UI_NO_COMPONENT,
           "focus: no such component");
    expect(ui_component_focus(&g_ctx, label) == WASMOS_ERR_UI_WRONG_KIND,
           "focus: a kind that takes no keys");
    expect(ui_component_set_default_focus(NULL, canvas) == WASMOS_INVAL,
           "set_default_focus: no context");
    expect(ui_component_set_default_focus(&g_ctx, missing) == WASMOS_ERR_UI_NO_COMPONENT,
           "set_default_focus: no such component");
    expect(ui_component_set_default_focus(&g_ctx, label) == WASMOS_ERR_UI_WRONG_KIND,
           "set_default_focus: a kind that takes no keys");
    expect(ui_component_set_canvas_wheel(&g_ctx, canvas, NULL) == WASMOS_ERR_NONE &&
               ui_component_focus(&g_ctx, canvas) == WASMOS_ERR_NONE &&
               ui_component_set_default_focus(&g_ctx, canvas) == WASMOS_ERR_NONE,
           "and each accepts a canvas");
    close_drawable_window();
}

static void test_keys_go_to_the_focused_canvas(void) {
    canvas_probe_t probe;
    memset(&probe, 0, sizeof(probe));
    open_drawable_window();
    const int32_t canvas = make_canvas(&probe, (ui_rect_t){0, 0, 32, 16});
    const int32_t label = make_child(g_ctx.root_id);
    gfx_event_record_t key = key_event(0x1E, 'a', UI_KEY_FLAG_DOWN);
    (void)ui_loop_handle_event(&g_ctx, &key);
    expect(probe.keys == 0, "an unfocused canvas hears no keys");
    expect(ui_component_focus(&g_ctx, canvas) == 0, "a canvas can be given focus");
    (void)ui_loop_handle_event(&g_ctx, &key);
    expect(probe.keys == 1 && ui_key_char(probe.last_key) == 'a' &&
               ui_key_scancode(probe.last_key) == 0x1Eu && probe.last_id == canvas,
           "then the key goes to it, its character and scancode both");
    gfx_event_record_t ctrl_c = key_event(0x2E, 'c', UI_KEY_FLAG_DOWN | UI_KEY_FLAG_CTRL);
    (void)ui_loop_handle_event(&g_ctx, &ctrl_c);
    expect(probe.keys == 2 && ui_key_char(probe.last_key) == 'c' &&
               probe.last_flags == (UI_KEY_FLAG_DOWN | UI_KEY_FLAG_CTRL),
           "with the modifiers held, so Ctrl+C is 'c' with UI_KEY_FLAG_CTRL");
    /* Regression: #1227 -- the character travelled as one byte, so AltGr+E
     * on a German keyboard (U+20AC) arrived as U+00AC. */
    gfx_event_record_t euro = key_event(0x12, 0x20AC, UI_KEY_FLAG_DOWN | UI_KEY_FLAG_ALTGR);
    (void)ui_loop_handle_event(&g_ctx, &euro);
    expect(probe.keys == 3 && ui_key_char(probe.last_key) == 0x20ACu &&
               ui_key_scancode(probe.last_key) == 0x12u,
           "a code point above U+00FF arrives whole");
    gfx_event_record_t up = key_event(0x1E, 'a', 0);
    (void)ui_loop_handle_event(&g_ctx, &up);
    expect(probe.keys == 3, "a key release is not a key");
    expect(ui_component_focus(&g_ctx, label) == WASMOS_ERR_UI_WRONG_KIND &&
               g_ctx.focused_component_id == canvas,
           "a label takes no keys, so it cannot have focus");
    expect(ui_component_focus(&g_ctx, 0) == 0 && g_ctx.focused_component_id == 0,
           "focus can be cleared");
    (void)ui_loop_handle_event(&g_ctx, &key);
    expect(probe.keys == 3, "and the canvas hears no more keys");
    close_drawable_window();
}

static void test_a_click_focuses_a_canvas(void) {
    canvas_probe_t probe;
    memset(&probe, 0, sizeof(probe));
    open_drawable_window();
    const int32_t canvas = make_canvas(&probe, (ui_rect_t){0, 0, 32, 16});
    gfx_event_record_t press =
        window_event(GFX_EVENT_POINTER, g_ctx.window_id, 10 | (5 << 12) | (1 << 24));
    (void)ui_loop_handle_event(&g_ctx, &press);
    expect(g_ctx.focused_component_id == canvas, "a click on a canvas gives it focus");
    gfx_event_record_t release = window_event(GFX_EVENT_POINTER, g_ctx.window_id, 10 | (5 << 12));
    (void)ui_loop_handle_event(&g_ctx, &release);
    gfx_event_record_t elsewhere =
        window_event(GFX_EVENT_POINTER, g_ctx.window_id, 50 | (40 << 12) | (1 << 24));
    (void)ui_loop_handle_event(&g_ctx, &elsewhere);
    expect(g_ctx.focused_component_id == 0, "a click elsewhere takes it away");
    close_drawable_window();
}

static void click_at(int32_t x, int32_t y) {
    gfx_event_record_t press =
        window_event(GFX_EVENT_POINTER, g_ctx.window_id, x | (y << 12) | (1 << 24));
    (void)ui_loop_handle_event(&g_ctx, &press);
    gfx_event_record_t release = window_event(GFX_EVENT_POINTER, g_ctx.window_id, x | (y << 12));
    (void)ui_loop_handle_event(&g_ctx, &release);
}

/* Regression: #431 -- a click on the terminal's padding, the root panel,
 * cleared keyboard focus, so nothing typed reached the shell until the grid
 * itself was clicked. */
static void test_a_click_beside_the_default_focus_keeps_it(void) {
    canvas_probe_t probe;
    memset(&probe, 0, sizeof(probe));
    open_drawable_window();
    const int32_t canvas = make_canvas(&probe, (ui_rect_t){0, 0, 32, 16});
    const int32_t label = make_child(g_ctx.root_id);
    expect(ui_component_set_default_focus(&g_ctx, label) == WASMOS_ERR_UI_WRONG_KIND &&
               g_ctx.default_focus_id == 0,
           "a label takes no keys, so it cannot be the default");
    expect(ui_component_set_default_focus(&g_ctx, canvas) == 0, "a canvas can be the default");
    expect(g_ctx.focused_component_id == 0, "naming the default does not move focus");
    click_at(50, 40);
    expect(g_ctx.focused_component_id == canvas,
           "a click where nothing takes keys focuses the default");
    gfx_event_record_t key = key_event(0x1E, 'a', UI_KEY_FLAG_DOWN);
    (void)ui_loop_handle_event(&g_ctx, &key);
    expect(probe.keys == 1 && probe.last_id == canvas, "and keys then go to it");
    expect(ui_component_set_default_focus(&g_ctx, 0) == 0, "the default can be cleared");
    click_at(50, 40);
    expect(g_ctx.focused_component_id == 0, "then such a click takes focus away again");
    close_drawable_window();
}

/* A paint that drew text the run cache does not hold yet, as a frame does
 * before its runs arrive. */
static void paint_missing_text(ui_context_t* ctx, int32_t id, ui_rect_t bounds, ui_rect_t clip,
                               void* user) {
    (void)id;
    (void)bounds;
    (void)clip;
    (void)user;
    ctx->text_misses++;
}

static void on_app_tick(void* user) {
    (void)user;
}

/* An app arms its own clock on the window's loop (poll_timeout_ms and
 * on_timeout, libsys.h); presenting a frame leaves it armed.
 *
 * Regression: #467 review loop -- ui_loop_drain wrote poll_timeout_ms = 0
 * after every frame it presented, so an app's idle tick (the media player's,
 * which asks the midi service where a song stands) stopped after the window's
 * first frame. */
static void test_a_frame_leaves_the_apps_tick_armed(void) {
    open_drawable_window();
    g_ctx.open_step = UI_OPEN_READY;
    g_ctx.gfx_endpoint = 9;
    g_ctx.loop.poll_timeout_ms = 250;
    g_ctx.loop.on_timeout = on_app_tick;
    g_ctx.dirty = 1;
    expect(ui_loop_drain(&g_ctx) == 0 && count_sent(GFX_IPC_PRESENT_WINDOW) == 1,
           "a frame is presented");
    expect(g_ctx.loop.poll_timeout_ms == 250 && g_ctx.loop.on_timeout == on_app_tick,
           "and the app's tick stays armed");

    /* A frame whose text is not fetched yet is held: the loop wakes within
     * 20 ms to see the hold's deadline, then the app's clock is back. */
    const int32_t canvas = ui_component_create_canvas(&g_ctx);
    (void)ui_component_set_canvas(&g_ctx, canvas, paint_missing_text, NULL, NULL);
    ui_component_append_child(&g_ctx, g_ctx.root_id, canvas);
    g_ctx.present_inflight = 0;
    g_ctx.dirty = 1;
    expect(ui_loop_drain(&g_ctx) == 0 && count_sent(GFX_IPC_PRESENT_WINDOW) == 1,
           "a frame with missing text is held");
    expect(g_ctx.loop.poll_timeout_ms == 20, "and the loop wakes within 20 ms meanwhile");
    g_ticks += UI_TEXT_HOLD_TICKS;
    expect(ui_loop_drain(&g_ctx) == 0 && count_sent(GFX_IPC_PRESENT_WINDOW) == 2,
           "past the hold it is presented");
    expect(g_ctx.loop.poll_timeout_ms == 250 && g_ctx.loop.on_timeout == on_app_tick,
           "and the app's tick is back");
    close_drawable_window();
}

/* A present the compositor's queue has no room for is sent again: the window
 * stays open and dirty, the loop wakes within 20 ms to send it, and the app's
 * clock is back once it went out. Every intent slot pending is the same
 * transient refusal, from the window's own loop. Any other failed send ends
 * the run with its own status.
 *
 * Regression: #424 -- ui_loop_drain returned -1 for a present refused
 * WASMOS_FULL, and ui_run ended the window on it: on aarch64 CI the terminal
 * closed right after a resize drag ("[terminal] grid 71x19", then "window
 * closed: run -1"), and no window was left with the focus. */
static void test_a_present_refused_for_a_full_queue_is_sent_again(void) {
    open_drawable_window();
    g_ctx.open_step = UI_OPEN_READY;
    g_ctx.gfx_endpoint = 9;
    g_ctx.loop.poll_timeout_ms = 250;
    g_ctx.loop.on_timeout = on_app_tick;
    g_ctx.dirty = 1;

    g_refuse_type = GFX_IPC_PRESENT_WINDOW;
    g_refuse_rc = WASMOS_FULL;
    g_refusals = 1;
    expect(ui_loop_drain(&g_ctx) == 0, "a present refused for a full queue does not end the run");
    expect(g_ctx.dirty == 1 && !g_ctx.present_inflight, "and the frame is still owed");
    expect(g_ctx.loop.poll_timeout_ms == 20, "and the loop wakes within 20 ms to send it");
    expect(ui_loop_drain(&g_ctx) == 0 && count_sent(GFX_IPC_PRESENT_WINDOW) == 1,
           "the next pass presents it");
    expect(g_ctx.present_inflight && g_ctx.dirty == 0, "and it is in flight");
    expect(g_ctx.loop.poll_timeout_ms == 250 && g_ctx.loop.on_timeout == on_app_tick,
           "and the app's tick is back");

    /* Every intent slot pending: refused before anything is sent. */
    g_ctx.present_inflight = 0;
    wasmos_sys_event_loop_t* loop = ui_ctx_loop(&g_ctx);
    int taken[WASMOS_SYS_INTENT_MAX] = {0};
    for (int i = 0; i < WASMOS_SYS_INTENT_MAX; ++i) {
        taken[i] = !loop->intents[i].in_use;
        loop->intents[i].in_use = 1;
    }
    g_ctx.dirty = 1;
    expect(ui_loop_drain(&g_ctx) == 0 && g_ctx.dirty == 1,
           "a present with every intent slot pending is owed, not failed");
    expect(g_ctx.loop.poll_timeout_ms == 20, "and the loop wakes within 20 ms for it");
    for (int i = 0; i < WASMOS_SYS_INTENT_MAX; ++i) {
        if (taken[i])
            loop->intents[i].in_use = 0;
    }
    expect(ui_loop_drain(&g_ctx) == 0 && count_sent(GFX_IPC_PRESENT_WINDOW) == 2,
           "and goes out once a slot is free");
    expect(g_ctx.loop.poll_timeout_ms == 250, "and the app's tick is back");

    /* A destination that is gone is no transient refusal. */
    g_ctx.present_inflight = 0;
    g_ctx.dirty = 1;
    g_refuse_rc = WASMOS_NOENT;
    g_refusals = 1;
    expect(ui_loop_drain(&g_ctx) == WASMOS_NOENT,
           "a present refused for any other reason ends the run with that status");
    expect(g_ctx.loop.poll_timeout_ms == 250, "and leaves the app's tick as it was");

    /* A hold that ran out and whose present is refused stays run out: the
     * next pass sends the frame without holding it again. */
    const int32_t canvas = ui_component_create_canvas(&g_ctx);
    (void)ui_component_set_canvas(&g_ctx, canvas, paint_missing_text, NULL, NULL);
    ui_component_append_child(&g_ctx, g_ctx.root_id, canvas);
    g_ctx.present_inflight = 0;
    g_ctx.dirty = 1;
    expect(ui_loop_drain(&g_ctx) == 0 && count_sent(GFX_IPC_PRESENT_WINDOW) == 2,
           "a frame with missing text is held");
    g_ticks += UI_TEXT_HOLD_TICKS;
    g_refuse_rc = WASMOS_FULL;
    g_refusals = 1;
    expect(ui_loop_drain(&g_ctx) == 0 && count_sent(GFX_IPC_PRESENT_WINDOW) == 2,
           "past the hold its present is refused for a full queue");
    expect(ui_loop_drain(&g_ctx) == 0 && count_sent(GFX_IPC_PRESENT_WINDOW) == 3,
           "and the next pass sends it, without a second hold");
    expect(g_ctx.loop.poll_timeout_ms == 250, "and the app's tick is back");

    g_refusals = 0;
    close_drawable_window();
}

/* The windows of an app share its loop, and so its clock: while any of them
 * owes a frame the loop wakes within 20 ms, and the app's own timeout comes
 * back once none does -- whichever window sends last, or is destroyed while
 * still owing one. */
static void test_an_apps_windows_share_one_wake(void) {
    enum { GFX_EP = 21 };
    ui_app_t app;
    ui_context_t a, b;
    expect(ui_app_init(&app, PROC_EP) == 0, "the app is set up");
    expect(ui_app_open(&app, &a, 200, 100, 0, NULL, NULL) == 0 &&
               ui_app_open(&app, &b, 200, 100, 0, NULL, NULL) == 0,
           "two windows open through it");
    ui_context_t* wins[2] = {&a, &b};
    for (int i = 0; i < 2; ++i) {
        wins[i]->gfx_endpoint = GFX_EP;
        wins[i]->window_id = 31 + i;
        wins[i]->open_step = UI_OPEN_READY;
        wins[i]->mapped_base = (uint8_t*)g_fb;
        wins[i]->width = FB_W;
        wins[i]->height = FB_H;
        ui_component_by_id(wins[i], wins[i]->root_id)->bounds = (ui_rect_t){0, 0, FB_W, FB_H};
        wins[i]->dirty = 1;
    }
    app.loop.poll_timeout_ms = 250;
    g_sent_count = 0;
    g_refuse_type = GFX_IPC_PRESENT_WINDOW;
    g_refuse_rc = WASMOS_FULL;
    g_refusals = 2;
    expect(ui_app_pump(&app) == 0 && count_sent(GFX_IPC_PRESENT_WINDOW) == 0 &&
               app.loop.poll_timeout_ms == 20,
           "both presents refused: the shared loop wakes within 20 ms");
    /* The window that first owed a frame sends first; the other still owes. */
    ui_context_t* first = app.windows;
    ui_context_t* second = first->app_next;
    expect(ui_loop_drain(first) == 0 && count_sent(GFX_IPC_PRESENT_WINDOW) == 1 &&
               app.loop.poll_timeout_ms == 20,
           "one sent, one still owed: it still wakes within 20 ms");
    expect(ui_loop_drain(second) == 0 && count_sent(GFX_IPC_PRESENT_WINDOW) == 2 &&
               app.loop.poll_timeout_ms == 250,
           "both sent: the app's own timeout is back");

    a.present_inflight = 0;
    a.dirty = 1;
    g_refusals = 1;
    expect(ui_app_pump(&app) == 0 && app.loop.poll_timeout_ms == 20, "a window owes a frame again");
    a.mapped_base = NULL;
    ui_destroy(&a);
    expect(app.loop.poll_timeout_ms == 250, "destroyed while owing it, the app's timeout is back");
    g_refusals = 0;
    b.mapped_base = NULL;
    ui_destroy(&b);
}

static wasmos_ipc_message_t gfx_reply(int32_t status, int32_t arg1) {
    wasmos_ipc_message_t m;
    memset(&m, 0, sizeof(m));
    m.type = GFX_IPC_RESP;
    m.arg0 = status;
    m.arg1 = arg1;
    return m;
}

static void test_a_window_opened_invisible_is_flagged_before_its_surface(void) {
    memset(g_sent, 0, sizeof(g_sent));
    g_sent_count = 0;
    expect(ui_open_with_flags(&g_ctx, PROC_EP, 320, 200, GFX_WINDOW_FLAG_INVISIBLE, NULL, NULL) ==
               0,
           "the window starts opening");
    expect(ui_window_set_flags(&g_ctx, 0) == WASMOS_ERR_GFX_INVALID,
           "a window request before the window exists is refused");
    g_ctx.gfx_endpoint = 9;
    ui_open_create(&g_ctx);
    wasmos_ipc_message_t created = gfx_reply(WASMOS_ERR_NONE, 42);
    ui_on_window_create(&g_ctx, &created);
    const sent_t* flags = last_sent(GFX_IPC_SET_WINDOW_FLAGS);
    expect(flags && flags->a0 == 42 && flags->a1 == (int32_t)GFX_WINDOW_FLAG_INVISIBLE,
           "the flags are set on the new window");
    expect(count_sent(GFX_IPC_GET_SURFACE_SPEC) == 0, "before any surface is asked for");
    wasmos_ipc_message_t flagged = gfx_reply(WASMOS_ERR_NONE, 0);
    ui_on_open_flags(&g_ctx, &flagged);
    expect(count_sent(GFX_IPC_GET_SURFACE_SPEC) == 1, "then the surface exchange starts");

    expect(ui_window_set_parent(&g_ctx, 5) == 0, "the window is made transient");
    const sent_t* parent = last_sent(GFX_IPC_SET_WINDOW_PARENT);
    expect(parent && parent->dest == 9 && parent->a0 == 42 && parent->a1 == 5,
           "for the window named, to the compositor");
    expect(ui_window_set_flags(&g_ctx, 0) == 0 && last_sent(GFX_IPC_SET_WINDOW_FLAGS)->a1 == 0,
           "and shown");
    expect(ui_window_focus(&g_ctx) == 0 && last_sent(GFX_IPC_FOCUS_WINDOW)->a0 == 42,
           "and focused");
    ui_destroy(&g_ctx);
}

/* ---- menus -------------------------------------------------------------------- */

/* A menu whose popups are already open on screen: `top` under the root, the
 * category `cat` under it, and the leaf `leaf` under that. Each open popup is
 * a window the compositor answered (popup_win_id) with a host surface. */
#define TOP_WIN 100
#define CAT_WIN 101
static uint32_t g_top_surface[160 * 22];
static uint32_t g_cat_surface[160 * 22];
static int g_leaf_clicks;
static int32_t g_top, g_cat, g_leaf;

static void on_leaf(ui_context_t* ctx, int32_t id, void* user) {
    (void)ctx;
    (void)id;
    (void)user;
    g_leaf_clicks++;
}

static ui_menu_item_data_t* menu_data(int32_t id) {
    return (ui_menu_item_data_t*)ui_component_by_id(&g_ctx, id)->component_data;
}

static void popup_shown(int32_t id, int32_t win, uint32_t* surface, int takes_focus) {
    ui_menu_item_data_t* d = menu_data(id);
    d->ctx = &g_ctx; /* as the popup's open leaves them */
    d->owner_id = id;
    d->dropdown_open = 1;
    d->popup_step = UI_POPUP_OPEN;
    d->popup_win_id = win;
    d->popup_base = (uint8_t*)surface;
    d->popup_w = 160;
    d->popup_h = 22;
    d->popup_hovered = -1;
    d->popup_revealed = 1;
    d->popup_take_focus = takes_focus;
    d->popup_has_focus = takes_focus;
}

static void open_nested_menu(int category_takes_focus) {
    open_drawable_window();
    g_leaf_clicks = 0;
    g_top = ui_component_create_menu_item(&g_ctx);
    expect(g_top > 0 && ui_component_append_child(&g_ctx, g_ctx.root_id, g_top) == 0,
           "a top-level menu");
    g_cat = ui_menu_item_add_item(&g_ctx, g_top, "Games");
    g_leaf = ui_menu_item_add_item(&g_ctx, g_cat, "Doom");
    expect(g_cat > 0 && g_leaf > 0, "with a category holding an entry");
    ui_component_set_button_action(&g_ctx, g_leaf, on_leaf, NULL);
    popup_shown(g_top, TOP_WIN, g_top_surface, 1);
    popup_shown(g_cat, CAT_WIN, g_cat_surface, category_takes_focus);
    if (category_takes_focus)
        menu_data(g_top)->popup_has_focus = 0;
}

static int menu_closed(int32_t id) {
    const ui_menu_item_data_t* d = menu_data(id);
    return !d->dropdown_open && d->popup_step == UI_POPUP_CLOSED;
}

/* Regression: #549 -- activating an entry in a submenu closed only the
 * submenu's popup; the top-level popup stayed on screen after the app the
 * entry started was running, and only a click elsewhere could close it. */
static void test_activating_a_nested_entry_closes_the_whole_menu(void) {
    open_nested_menu(1);
    gfx_event_record_t press = window_event(GFX_EVENT_POINTER, CAT_WIN, 10 | (5 << 12) | (1 << 24));
    gfx_event_record_t release = window_event(GFX_EVENT_POINTER, CAT_WIN, 10 | (5 << 12));
    (void)ui_loop_handle_event(&g_ctx, &press);
    (void)ui_loop_handle_event(&g_ctx, &release);
    expect(g_leaf_clicks == 1, "releasing on the entry activates it");
    expect(menu_closed(g_cat), "the submenu closes");
    expect(menu_closed(g_top), "and so does the menu it opened from");
    close_drawable_window();
}

/* Regression: #550 -- a top-level popup was kept open on losing focus whenever
 * a submenu had a window, which a submenu merely previewed under the pointer
 * has too. After hovering a category, a click on the desktop (the compositor
 * blurs the popup) left the whole menu on screen with nothing to close it. */
static void test_a_click_outside_closes_a_menu_with_a_previewed_submenu(void) {
    open_nested_menu(0);
    gfx_event_record_t lost = window_event(GFX_EVENT_FOCUS_LOST, TOP_WIN, 0);
    (void)ui_loop_handle_event(&g_ctx, &lost);
    ui_menu_resolve_focus_loss(&g_ctx);
    expect(menu_closed(g_top) && menu_closed(g_cat),
           "losing focus to nothing closes the menu and its previewed submenu");
    close_drawable_window();
}

/* A press inside a previewed submenu: the compositor focuses the submenu's
 * popup first (FOCUS_LOST for the menu, FOCUS_GAINED for the submenu), then
 * delivers the press and the release. The menu must survive the focus move
 * and the entry be activated. */
static void test_a_click_in_a_previewed_submenu_activates_its_entry(void) {
    open_nested_menu(0);
    gfx_event_record_t lost = window_event(GFX_EVENT_FOCUS_LOST, TOP_WIN, 0);
    gfx_event_record_t gained = window_event(GFX_EVENT_FOCUS_GAINED, CAT_WIN, 0);
    gfx_event_record_t press = window_event(GFX_EVENT_POINTER, CAT_WIN, 10 | (5 << 12) | (1 << 24));
    gfx_event_record_t release = window_event(GFX_EVENT_POINTER, CAT_WIN, 10 | (5 << 12));
    (void)ui_loop_handle_event(&g_ctx, &lost);
    (void)ui_loop_handle_event(&g_ctx, &gained);
    ui_menu_resolve_focus_loss(&g_ctx);
    expect(!menu_closed(g_top) && !menu_closed(g_cat),
           "the focus moving into the previewed submenu keeps the menu");
    (void)ui_loop_handle_event(&g_ctx, &press);
    (void)ui_loop_handle_event(&g_ctx, &release);
    expect(g_leaf_clicks == 1, "the entry under the release is activated");
    expect(menu_closed(g_top) && menu_closed(g_cat), "and the whole menu closes");
    close_drawable_window();
}

static void test_focus_moving_into_a_submenu_keeps_the_menu(void) {
    open_nested_menu(0);
    gfx_event_record_t lost = window_event(GFX_EVENT_FOCUS_LOST, TOP_WIN, 0);
    gfx_event_record_t gained = window_event(GFX_EVENT_FOCUS_GAINED, CAT_WIN, 0);
    (void)ui_loop_handle_event(&g_ctx, &lost);
    (void)ui_loop_handle_event(&g_ctx, &gained);
    ui_menu_resolve_focus_loss(&g_ctx);
    expect(!menu_closed(g_top) && !menu_closed(g_cat),
           "focus handed to a popup of the same menu keeps it open");
    close_drawable_window();
}

/* A window resized between the surface spec and the first attach refuses a
 * surface of the old size (GFX_INVALID); the open asks for the spec again.
 * Regression: #481 (review of #559) -- the compositor now refuses a surface
 * smaller than the window, and a refused FIRST attach failed the whole open,
 * so an app resized while it opened never came up. */
static void test_a_refused_first_surface_asks_for_the_spec_again(void) {
    memset(g_sent, 0, sizeof(g_sent));
    g_sent_count = 0;
    g_xfer_ok = 1;
    expect(ui_open_with_flags(&g_ctx, PROC_EP, 320, 200, 0, NULL, NULL) == 0,
           "the window starts opening");
    g_ctx.gfx_endpoint = 9;
    ui_open_create(&g_ctx);
    wasmos_ipc_message_t created = gfx_reply(WASMOS_ERR_NONE, 42);
    ui_on_window_create(&g_ctx, &created);
    if (count_sent(GFX_IPC_GET_SURFACE_SPEC) == 0) {
        wasmos_ipc_message_t flagged = gfx_reply(WASMOS_ERR_NONE, 0);
        ui_on_open_flags(&g_ctx, &flagged);
    }
    expect(count_sent(GFX_IPC_GET_SURFACE_SPEC) == 1, "the surface exchange starts");
    wasmos_ipc_message_t spec = gfx_reply(WASMOS_ERR_NONE, 320 * 4);
    spec.arg2 = 320 * 4 * 200;
    spec.arg3 = (320 << 16) | 200;
    ui_on_surface_spec(&g_ctx, &spec);
    expect(count_sent(GFX_IPC_ATTACH_SURFACE) == 1, "a surface is attached");
    wasmos_ipc_message_t refused = gfx_reply(WASMOS_ERR_GFX_INVALID, 0);
    g_releases = 0;
    ui_on_surface_attach(&g_ctx, &refused);
    expect(g_ctx.open_step == UI_OPEN_SURFACE, "the refusal does not fail the open");
    expect(g_releases == 1, "the refused surface is released");
    expect(count_sent(GFX_IPC_GET_SURFACE_SPEC) == 2, "the spec is asked for again");
    /* A refused spec is not a refused surface: the open fails. */
    wasmos_ipc_message_t gone = gfx_reply(WASMOS_ERR_GFX_INVALID, 0);
    ui_on_surface_spec(&g_ctx, &gone);
    expect(g_ctx.open_step == UI_OPEN_FAILED, "a refused spec fails the open");
    ui_destroy(&g_ctx);
    g_xfer_ok = 0;
}

/* One app, two windows, one endpoint: each pushed event names its window in
 * arg0 (doc 20, "Event Routing"), and the app hands it to that window only --
 * a key to the focused canvas of the window it names, a close request to that
 * window -- and drops one naming no window of its. A window that closes
 * leaves the app's list; the app goes on. */
static void ignore_reply(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    (void)msg;
}

static void test_an_app_routes_each_event_to_its_window(void) {
    enum { GFX_EP = 21, WIN_A = 31, WIN_B = 32 };
    ui_app_t app;
    ui_context_t a, b;
    canvas_probe_t probe_a, probe_b;
    memset(&probe_a, 0, sizeof(probe_a));
    memset(&probe_b, 0, sizeof(probe_b));
    expect(ui_app_init(&app, PROC_EP) == 0, "the app is set up");
    expect(ui_app_open(&app, &a, 200, 100, 0, NULL, NULL) == 0 &&
               ui_app_open(&app, &b, 200, 100, 0, NULL, NULL) == 0,
           "two windows open through it");
    expect(a.event_endpoint == app.endpoint && b.event_endpoint == app.endpoint &&
               ui_loop(&a) == ui_app_loop(&app) && ui_loop(&b) == ui_app_loop(&app),
           "both run on the app's endpoint and loop");
    ui_context_t* wins[2] = {&a, &b};
    canvas_probe_t* probes[2] = {&probe_a, &probe_b};
    const int32_t ids[2] = {WIN_A, WIN_B};
    for (int i = 0; i < 2; ++i) {
        wins[i]->gfx_endpoint = GFX_EP;
        wins[i]->window_id = ids[i];
        const int32_t canvas = ui_component_create_canvas(wins[i]);
        expect(canvas > 0 && ui_component_append_child(wins[i], wins[i]->root_id, canvas) == 0 &&
                   ui_component_set_canvas(wins[i], canvas, probe_paint, probe_key, probes[i]) ==
                       0 &&
                   ui_component_focus(wins[i], canvas) == 0,
               "each window has a focused canvas");
    }
    gfx_event_record_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.window_id = WIN_B;
    ev.event_type = GFX_EVENT_KEY;
    ev.arg1 = 'a';
    ev.arg2 = 1;
    ev.arg3 = 0x1E;
    ui_app_on_gfx_event(&app, &ev);
    expect(probe_b.keys == 1 && probe_a.keys == 0, "a key for B reaches B's canvas only");
    ev.window_id = WIN_A;
    ui_app_on_gfx_event(&app, &ev);
    expect(probe_a.keys == 1 && probe_b.keys == 1, "and one for A reaches A's");
    ev.window_id = 99;
    ui_app_on_gfx_event(&app, &ev);
    expect(probe_a.keys == 1 && probe_b.keys == 1, "a key naming no window of the app is dropped");
    ev.window_id = WIN_B;
    ev.event_type = GFX_EVENT_CLOSE_REQUEST;
    ev.arg1 = WIN_B;
    ev.arg2 = 0;
    ui_app_on_gfx_event(&app, &ev);
    expect(b.close_requested && !a.close_requested, "a close request closes its window only");
    /* A request of B's still in flight on the shared loop must not resolve
     * against B once it is gone (its context is zeroed, and may be reopened). */
    int32_t pending = 0;
    expect(wasmos_sys_intent_send(ui_loop(&b),
                                  GFX_EP,
                                  b.event_endpoint,
                                  GFX_IPC_FOCUS_WINDOW,
                                  WIN_B,
                                  0,
                                  0,
                                  0,
                                  ignore_reply,
                                  &b,
                                  &pending) == 0,
           "B has a request in flight");
    ui_destroy(&b);
    int left = 0;
    for (int32_t i = 0; i < WASMOS_SYS_INTENT_MAX; ++i)
        left += app.loop.intents[i].in_use && app.loop.intents[i].user == &b;
    expect(left == 0, "closing B cancels its requests on the app's loop");
    expect(app.windows == &a && a.app_next == NULL, "B leaves the app's windows");
    ui_destroy(&a);
    expect(app.windows == NULL, "and so does A");
}

/* ---- context menus ------------------------------------------------------------ */

/* A context menu is a MENU_ITEM never in the tree, opened at a window point by
 * ui_menu_popup(): it asks where the window is and how large the display is,
 * then opens its popup there, kept on the display, with the focus. */
static int32_t g_ctx_menu, g_ctx_sub;

static void make_context_menu(void) {
    open_drawable_window();
    g_ctx.gfx_endpoint = 9;
    g_sent_count = 0;
    g_ctx_menu = ui_component_create_menu_item(&g_ctx);
    expect(g_ctx_menu > 0 && ui_menu_item_add_item(&g_ctx, g_ctx_menu, "Open") > 0,
           "a context menu with an entry");
    g_ctx_sub = ui_menu_item_add_item(&g_ctx, g_ctx_menu, "Open with");
    expect(g_ctx_sub > 0 && ui_menu_item_add_item(&g_ctx, g_ctx_sub, "Viewer") > 0,
           "and a submenu");
}

/* Answer the steps placing `menu`: its window is at (wx, wy) on a display of
 * dw x dh. The display is asked for only when the position was answered and
 * the menu still wants to open. */
static void place_menu(int32_t menu, int32_t status, int32_t wx, int32_t wy, int32_t dw,
                       int32_t dh) {
    ui_menu_item_data_t* d = menu_data(menu);
    const int asked = count_sent(GFX_IPC_GET_DISPLAY_INFO);
    wasmos_ipc_message_t pos = gfx_reply(status, wx);
    pos.arg2 = wy;
    ui_popup_on_position(d, &pos);
    if (count_sent(GFX_IPC_GET_DISPLAY_INFO) == asked)
        return;
    wasmos_ipc_message_t display = gfx_reply(WASMOS_ERR_NONE, dw);
    display.arg2 = dh;
    ui_popup_on_display(d, &display);
}

/* Answer the popup's CREATE_WINDOW and SET_WINDOW_FLAGS, so it moves. */
static void create_popup(int32_t menu) {
    ui_menu_item_data_t* d = menu_data(menu);
    wasmos_ipc_message_t created = gfx_reply(WASMOS_ERR_NONE, 77);
    ui_popup_on_create(d, &created);
    wasmos_ipc_message_t flagged = gfx_reply(WASMOS_ERR_NONE, 0);
    ui_popup_on_flags(d, &flagged);
}

static void test_a_context_menu_opens_at_the_pointer(void) {
    make_context_menu();
    expect(ui_menu_popup(&g_ctx, g_ctx_menu, 50, 60) == WASMOS_ERR_NONE, "the menu is asked for");
    const sent_t* asked = last_sent(GFX_IPC_GET_WINDOW_POSITION);
    expect(asked && asked->a0 == g_ctx.window_id, "it asks where its window is");
    expect(count_sent(GFX_IPC_CREATE_WINDOW) == 0, "and opens nothing before the answer");
    place_menu(g_ctx_menu, WASMOS_ERR_NONE, 100, 200, 800, 600);
    expect(count_sent(GFX_IPC_CREATE_WINDOW) == 1, "the popup opens once it is placed");
    expect(g_ctx.display_w == 800 && g_ctx.display_h == 600, "the display's size is kept");
    expect(menu_data(g_ctx_menu)->popup_take_focus, "a context menu takes the focus");
    create_popup(g_ctx_menu);
    const sent_t* moved = last_sent(GFX_IPC_MOVE_WINDOW);
    expect(moved && moved->a0 == 77 && moved->a1 == 150 && moved->a2 == 260,
           "at the window point on screen");
    close_drawable_window();
}

static void test_a_context_menu_stays_on_the_display(void) {
    make_context_menu();
    expect(ui_menu_popup(&g_ctx, g_ctx_menu, 700, 560) == WASMOS_ERR_NONE, "the menu is asked for");
    place_menu(g_ctx_menu, WASMOS_ERR_NONE, 100, 0, 800, 600);
    create_popup(g_ctx_menu);
    const sent_t* moved = last_sent(GFX_IPC_MOVE_WINDOW);
    /* Two 22 px rows, 160 px wide, at (800, 560) on an 800 x 600 display. */
    expect(moved && moved->a1 == 800 - 160, "a menu crossing the right edge moves left");
    expect(moved && moved->a2 == 560 - 44, "one crossing the bottom opens upward");
    close_drawable_window();
}

static void test_a_submenu_crossing_the_right_edge_opens_to_the_left(void) {
    make_context_menu();
    g_ctx.display_w = 800;
    g_ctx.display_h = 600;
    ui_component_t* row = ui_component_by_id(&g_ctx, g_ctx_sub);
    row->bounds = (ui_rect_t){640, 100, 160, 22};
    int32_t x = 0, y = 0;
    ui_menu_item_popup_position(&g_ctx, row, 1, &x, &y, NULL, NULL);
    expect(x == 640 - 160 && y == 100, "the submenu opens left of its row");
    row->bounds.x = 100;
    ui_menu_item_popup_position(&g_ctx, row, 1, &x, &y, NULL, NULL);
    expect(x == 100 + 160, "and right of it where there is room");
    close_drawable_window();
}

static void test_a_context_menu_closed_while_placed_never_opens(void) {
    make_context_menu();
    expect(ui_menu_popup(&g_ctx, g_ctx_menu, 50, 60) == WASMOS_ERR_NONE, "the menu is asked for");
    ui_menu_item_dismiss_popup(&g_ctx, NULL);
    place_menu(g_ctx_menu, WASMOS_ERR_NONE, 100, 200, 800, 600);
    ui_menu_item_sync_popup(&g_ctx, ui_component_by_id(&g_ctx, g_ctx_menu));
    expect(count_sent(GFX_IPC_CREATE_WINDOW) == 0,
           "a menu closed before it is placed stays closed");
    expect(menu_closed(g_ctx_menu), "and is closed");
    close_drawable_window();
}

/* A right click elsewhere while a context menu shows: the press takes the
 * focus from the popup (FOCUS_LOST, settled at the next drain), and the click
 * opens the menu again at the new point before that drain. The focus loss is
 * about the menu that was open, which the new popup closes itself; it must
 * not close the new one. */
static void test_a_context_menu_reopened_before_a_focus_loss_settles_stays(void) {
    make_context_menu();
    menu_data(g_ctx_menu)->popup_win_id = 0;
    popup_shown(g_ctx_menu, TOP_WIN, g_top_surface, 1);
    gfx_event_record_t lost = window_event(GFX_EVENT_FOCUS_LOST, TOP_WIN, 0);
    (void)ui_loop_handle_event(&g_ctx, &lost);
    expect(ui_menu_popup(&g_ctx, g_ctx_menu, 80, 90) == WASMOS_ERR_NONE, "the menu is asked again");
    ui_menu_resolve_focus_loss(&g_ctx);
    place_menu(g_ctx_menu, WASMOS_ERR_NONE, 100, 200, 800, 600);
    expect(count_sent(GFX_IPC_CREATE_WINDOW) == 1, "the menu opens at the new point");
    close_drawable_window();
}

static void test_a_context_menu_not_placed_stays_closed(void) {
    make_context_menu();
    expect(ui_menu_popup(&g_ctx, g_ctx_menu, 50, 60) == WASMOS_ERR_NONE, "the menu is asked for");
    place_menu(g_ctx_menu, WASMOS_ERR_GFX_PERMISSION, 0, 0, 0, 0);
    ui_menu_item_sync_popup(&g_ctx, ui_component_by_id(&g_ctx, g_ctx_menu));
    expect(count_sent(GFX_IPC_CREATE_WINDOW) == 0, "a refused position opens nothing");
    expect(menu_closed(g_ctx_menu), "and leaves the menu closed, not retried");
    close_drawable_window();
}

static void test_ui_menu_popup_refuses_what_is_not_a_context_menu(void) {
    make_context_menu();
    expect(ui_menu_popup(&g_ctx, g_ctx_sub, 1, 1) == WASMOS_ERR_GFX_INVALID,
           "an entry of another menu is refused");
    const int32_t empty = ui_component_create_menu_item(&g_ctx);
    expect(ui_menu_popup(&g_ctx, empty, 1, 1) == WASMOS_ERR_GFX_INVALID,
           "a menu without entries is refused");
    expect(ui_menu_popup(&g_ctx, g_ctx.root_id, 1, 1) == WASMOS_ERR_GFX_INVALID,
           "a component that is no menu is refused");
    g_ctx.window_id = 0;
    expect(ui_menu_popup(&g_ctx, g_ctx_menu, 1, 1) == WASMOS_ERR_GFX_BUSY,
           "a window not open yet is busy");
    expect(count_sent(GFX_IPC_GET_WINDOW_POSITION) == 0, "and nothing is asked");
    close_drawable_window();
}

static void test_removed_components_free_their_slots(void) {
    open_drawable_window();
    const int32_t menu = ui_component_create_menu_item(&g_ctx);
    const int32_t a = ui_menu_item_add_item(&g_ctx, menu, "a");
    const int32_t b = ui_menu_item_add_item(&g_ctx, menu, "b");
    const int32_t b1 = ui_menu_item_add_item(&g_ctx, b, "b1");
    expect(menu > 0 && a > 0 && b > 0 && b1 > 0, "a menu with entries and a submenu");
    g_ctx.focused_component_id = b1;
    const int32_t count = g_ctx.component_count;
    ui_component_remove_children(&g_ctx, menu);
    expect(!ui_component_by_id(&g_ctx, a) && !ui_component_by_id(&g_ctx, b) &&
               !ui_component_by_id(&g_ctx, b1),
           "the entries and theirs are gone");
    expect(ui_component_by_id(&g_ctx, menu)->first_child_id == 0, "the menu has none");
    expect(g_ctx.focused_component_id == 0, "a removed component loses the focus");
    const int32_t c = ui_menu_item_add_item(&g_ctx, menu, "c");
    const int32_t d = ui_menu_item_add_item(&g_ctx, menu, "d");
    const int32_t e = ui_menu_item_add_item(&g_ctx, menu, "e");
    expect(g_ctx.component_count == count, "new components take the freed slots");
    expect(c > b1 && d > c && e > d, "with ids never used before");
    expect(strcmp(ui_component_get_text(&g_ctx, d), "d") == 0, "and their own text");
    close_drawable_window();
}

static void test_a_list_rows_rect_is_where_a_press_finds_it(void) {
    open_drawable_window();
    const int32_t list = ui_component_create_list_view(&g_ctx);
    expect(list > 0, "a list view");
    for (int i = 0; i < 20; ++i)
        expect(ui_component_list_append(&g_ctx, list, "row") == i, "with rows");
    ui_component_t* c = ui_component_by_id(&g_ctx, list);
    c->bounds = (ui_rect_t){10, 20, 100, 80};
    ui_rect_t r;
    expect(ui_component_list_row_rect(&g_ctx, list, 2, &r) == 1, "row 2 is in sight");
    expect(ui_rows_index_at(c, r.x + r.w / 2, r.y + r.h / 2) == 2, "and a press there finds it");
    expect(ui_component_list_row_rect(&g_ctx, list, 19, &r) == 0, "row 19 is below the view");
    expect(ui_component_list_row_rect(&g_ctx, list, 20, &r) == 0, "there is no row 20");
    expect(ui_component_list_row_rect(&g_ctx, g_ctx.root_id, 0, &r) == -1,
           "a component without rows has none");
    close_drawable_window();
}

static int g_located_status = 1;
static int32_t g_located_x, g_located_y;
static void on_located(ui_context_t* ctx, int32_t status, int32_t x, int32_t y, void* user) {
    (void)ctx;
    (void)user;
    g_located_status = status;
    g_located_x = x;
    g_located_y = y;
}

static void test_a_window_asks_where_it_is(void) {
    open_drawable_window();
    g_ctx.gfx_endpoint = 9;
    g_sent_count = 0;
    expect(ui_window_locate(&g_ctx, on_located, NULL) == WASMOS_ERR_NONE, "the window asks");
    const sent_t* asked = last_sent(GFX_IPC_GET_WINDOW_POSITION);
    expect(asked && asked->a0 == g_ctx.window_id, "the compositor about its window");
    expect(ui_window_locate(&g_ctx, on_located, NULL) == WASMOS_ERR_GFX_BUSY,
           "one question at a time");
    wasmos_ipc_message_t pos = gfx_reply(WASMOS_ERR_NONE, 33);
    pos.arg2 = 44;
    ui_on_window_position(&g_ctx, &pos);
    expect(g_located_status == WASMOS_ERR_NONE && g_located_x == 33 && g_located_y == 44,
           "and hears the answer");
    expect(ui_window_locate(&g_ctx, on_located, NULL) == WASMOS_ERR_NONE, "then may ask again");
    close_drawable_window();
}

int main(void) {
    static const wasmos_test_void_case_t cases[] = {
        {"a context menu opens at the pointer", test_a_context_menu_opens_at_the_pointer},
        {"a blit converts and stays inside the clip",
         test_a_blit_converts_and_stays_inside_the_clip},
        {"a context menu stays on the display", test_a_context_menu_stays_on_the_display},
        {"a submenu crossing the right edge opens to the left",
         test_a_submenu_crossing_the_right_edge_opens_to_the_left},
        {"a context menu closed while placed never opens",
         test_a_context_menu_closed_while_placed_never_opens},
        {"a context menu not placed stays closed", test_a_context_menu_not_placed_stays_closed},
        {"a context menu reopened before a focus loss settles stays",
         test_a_context_menu_reopened_before_a_focus_loss_settles_stays},
        {"ui_menu_popup refuses what is not a context menu",
         test_ui_menu_popup_refuses_what_is_not_a_context_menu},
        {"removed components free their slots", test_removed_components_free_their_slots},
        {"a list row's rect is where a press finds it",
         test_a_list_rows_rect_is_where_a_press_finds_it},
        {"a window asks where it is", test_a_window_asks_where_it_is},
        {"an app routes each event to its window", test_an_app_routes_each_event_to_its_window},
        {"activating a nested entry closes the whole menu",
         test_activating_a_nested_entry_closes_the_whole_menu},
        {"a click outside closes a menu with a previewed submenu",
         test_a_click_outside_closes_a_menu_with_a_previewed_submenu},
        {"focus moving into a submenu keeps the menu",
         test_focus_moving_into_a_submenu_keeps_the_menu},
        {"a click in a previewed submenu activates its entry",
         test_a_click_in_a_previewed_submenu_activates_its_entry},
        {"a refused first surface asks for the spec again",
         test_a_refused_first_surface_asks_for_the_spec_again},
        {"text without a face uses the window font", test_text_without_a_face_uses_the_window_font},
        {"a face opens after the window font, then fetches its metrics",
         test_a_face_opens_after_the_window_font_then_fetches_its_metrics},
        {"a face is inherited part by part", test_a_face_is_inherited_part_by_part},
        {"one face per font and size", test_one_face_per_font_and_size},
        {"text in two faces is two runs", test_text_in_two_faces_is_two_runs},
        {"a refused face draws in the window font", test_a_refused_face_draws_in_the_window_font},
        {"a bad face is refused", test_a_bad_face_is_refused},
        {"a canvas paints only inside itself", test_a_canvas_paints_only_inside_itself},
        {"the canvas calls answer packed codes", test_the_canvas_calls_answer_packed_codes},
        {"keys go to the focused canvas", test_keys_go_to_the_focused_canvas},
        {"a click focuses a canvas", test_a_click_focuses_a_canvas},
        {"a click beside the default focus keeps it",
         test_a_click_beside_the_default_focus_keeps_it},
        {"a frame leaves the app's tick armed", test_a_frame_leaves_the_apps_tick_armed},
        {"a present refused for a full queue is sent again",
         test_a_present_refused_for_a_full_queue_is_sent_again},
        {"an app's windows share one wake", test_an_apps_windows_share_one_wake},
        {"a window opened invisible is flagged before its surface",
         test_a_window_opened_invisible_is_flagged_before_its_surface},
    };
    const uint64_t seed = wasmos_test_run_all_void(cases, (int)(sizeof(cases) / sizeof(cases[0])));
    printf("test_libui_window: %d checks, %d failures\n", g_checks, g_failures);
    if (g_failures) {
        wasmos_test_report_seed(seed);
    }
    return g_failures == 0 ? 0 : 1;
}
