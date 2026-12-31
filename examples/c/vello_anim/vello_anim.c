/* vello_anim - the Vello playground's welcome scene (vello_scene.c), rendered
 * by libvector.wlp (wasmos/libvector.h, Vello's CPU renderer) and animated in
 * a libui window.
 *
 * The window is 640x400 and holds one CANVAS. Each paint renders the scene at
 * the time since the first frame into a canvas-sized vector canvas and copies
 * its premultiplied RGBA pixels into the window surface with ui_canvas_blit
 * (libui_canvas.h). The next frame is asked for by a timer on the window's
 * loop, due `interval_ms` after the paint began (at once when the paint took
 * longer), which marks the window dirty: the loop parks between frames, and
 * libui presents at most one frame at a time.
 *
 * The font is Roboto Regular, read at start from /wasmos/system/fonts/roboto.ttf,
 * the face the font service loads as FONT_ID_ROBOTO.
 *
 * Usage: vello_anim [frames [interval_ms]]. With frames 0 (the default) it runs
 * until the window is closed; otherwise it closes after that many frames.
 * interval_ms defaults to 16.
 *
 * Prints (WASMOS):
 *   "vello_anim: oracle t=<ms> fnv1a <hex>": the scene at t = 0 and t = 1000 ms
 *     rendered at 640x400 before the window opens, for the host oracle
 *     (LIBVECTOR_HOST below, tests/test_vello_anim.py);
 *   "vello_anim: blit 640x400 x100 ticks <t> (<hz> Hz)": 100 ui_canvas_blit
 *     copies of a frame into a scratch surface took t ticks;
 *   "vello_anim: window ready": the window can be drawn;
 *   "vello_anim: frame 0 <w>x<h> fnv1a <hex>": the first frame drawn (t = 0);
 *   "vello_anim: frames <n> elapsed <ticks> render <ticks> blit <ticks> (<hz> Hz)
 *     last t=<ms> fnv1a <hex>": after the last frame, the frames drawn, the
 *     ticks from the first paint to the last, the ticks spent rendering and
 *     copying, and the last frame's time and checksum.
 *
 * The same file built on the host (LIBVECTOR_HOST) against a native build of
 * the crate at the scalar level, with vello_scene.c compiled
 * -ffp-contract=off (examples/c/libvector_probe/libvector_probe.c names the
 * commands), takes the font's path as argv[1] and prints the oracle lines and
 * the host's time for 100 frames. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "vello_scene.h"

#ifdef LIBVECTOR_HOST
#include <time.h>

#include "wasmos_status.h"
#else
#include "wasmos/api.h"
#include "wasmos/ipc.h" /* WASMOS_SCHED_TICK_HZ */
#include "wasmos/libui.h"
#include "wasmos/startup.h"
#endif

#define WIN_W 640
#define WIN_H 400
#define FONT_PATH "/wasmos/system/fonts/roboto.ttf"

/* The whole of the file at `path` in a malloc'd buffer, its size in *len;
 * NULL when it cannot be read. */
static uint8_t* read_file(const char* path, uint32_t* len) {
    FILE* f = fopen(path, "rb");
    if (!f) {
        return NULL;
    }
    uint32_t cap = 128u * 1024u;
    uint32_t n = 0;
    uint8_t* buf = (uint8_t*)malloc(cap);
    while (buf) {
        size_t got = fread(buf + n, 1, cap - n, f);
        n += (uint32_t)got;
        if (n < cap) {
            break;
        }
        uint8_t* grown = (uint8_t*)realloc(buf, (size_t)cap * 2u);
        if (!grown) {
            free(buf);
            buf = NULL;
            break;
        }
        buf = grown;
        cap *= 2u;
    }
    fclose(f);
    *len = n;
    return buf;
}

/* The scene at `ms` milliseconds into `c` (WIN_W x WIN_H), and its checksum. */
static uint32_t oracle_frame(wasmos_vector_canvas_t* c, const wasmos_vector_font_t* font, int ms) {
    vello_scene_draw(c, font, WIN_W, WIN_H, (double)ms / 1000.0);
    return vello_scene_fnv1a(wasmos_vector_pixels(c), (unsigned long)WIN_W * WIN_H * 4u);
}

static void print_oracle(wasmos_vector_canvas_t* c, const wasmos_vector_font_t* font) {
    printf("vello_anim: oracle t=0 fnv1a %08x\n", (unsigned)oracle_frame(c, font, 0));
    printf("vello_anim: oracle t=1000 fnv1a %08x\n", (unsigned)oracle_frame(c, font, 1000));
}

#ifdef LIBVECTOR_HOST

int main(int argc, char** argv) {
    uint32_t len = 0;
    uint8_t* bytes = argc > 1 ? read_file(argv[1], &len) : NULL;
    wasmos_vector_font_t* font = NULL;
    wasmos_vector_canvas_t* c = NULL;
    if (bytes) {
        (void)wasmos_vector_font_new(bytes, len, &font);
    }
    (void)wasmos_vector_canvas_new(WIN_W, WIN_H, &c);
    if (!font || !c) {
        printf("vello_anim: usage: vello_anim_host <roboto.ttf> [pixels.raw]\n");
        return 1;
    }
    print_oracle(c, font);
    if (argc > 2) {
        /* The t = 0 frame's raw pixels, for looking at. */
        FILE* f = fopen(argv[2], "wb");
        if (f) {
            (void)oracle_frame(c, font, 0);
            fwrite(wasmos_vector_pixels(c), 1, (size_t)WIN_W * WIN_H * 4u, f);
            fclose(f);
        }
    }
    struct timespec a;
    struct timespec b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    for (int i = 0; i < 100; i++) {
        vello_scene_draw(c, font, WIN_W, WIN_H, (double)i / 60.0);
    }
    clock_gettime(CLOCK_MONOTONIC, &b);
    printf("vello_anim: host 100 frames us %lld\n",
           (long long)(b.tv_sec - a.tv_sec) * 1000000LL + (b.tv_nsec - a.tv_nsec) / 1000);
    wasmos_vector_canvas_free(c);
    wasmos_vector_font_free(font);
    free(bytes);
    return 0;
}

#else

static struct {
    ui_context_t ui;
    wasmos_sys_timer_t tick;
    wasmos_vector_font_t* font;
    wasmos_vector_canvas_t* canvas; /* sized to the canvas component's bounds */
    int32_t canvas_w;
    int32_t canvas_h;
    uint32_t frames_target; /* 0: until the window closes */
    int32_t interval_ms;
    uint32_t frames;
    int32_t first_tick;
    int32_t last_tick;
    uint32_t render_ticks;
    uint32_t blit_ticks;
    int32_t last_ms;
    uint32_t last_sum;
} g_app;

/* The cost of the copy alone: BLIT_ROUNDS ui_canvas_blit calls of a 640x400
 * RGBA frame into a scratch surface, timed over all of them, since one copy
 * is shorter than a scheduler tick. ui_canvas_blit reads only the context's
 * surface fields. */
#define BLIT_ROUNDS 100
static ui_context_t g_scratch;

static void blit_benchmark(const uint8_t* rgba) {
    g_scratch.width = WIN_W;
    g_scratch.height = WIN_H;
    g_scratch.mapped_base = (uint8_t*)malloc((size_t)WIN_W * WIN_H * 4u);
    if (!g_scratch.mapped_base) {
        return;
    }
    const ui_rect_t all = {0, 0, WIN_W, WIN_H};
    const int32_t start = wasmos_sched_ticks();
    for (int i = 0; i < BLIT_ROUNDS; i++) {
        ui_canvas_blit(
            &g_scratch, 0, 0, WIN_W, WIN_H, rgba, WIN_W * 4, UI_PIXELS_RGBA8_PREMUL, all);
    }
    printf("vello_anim: blit %dx%d x%d ticks %d (%d Hz)\n",
           WIN_W,
           WIN_H,
           BLIT_ROUNDS,
           (int)(wasmos_sched_ticks() - start),
           (int)WASMOS_SCHED_TICK_HZ);
    free(g_scratch.mapped_base);
    g_scratch.mapped_base = NULL;
}

static void on_tick(void* user) {
    (void)user;
    ui_mark_dirty(&g_app.ui);
}

static void on_paint(ui_context_t* ctx, int32_t id, ui_rect_t bounds, ui_rect_t clip, void* user) {
    (void)id;
    (void)user;
    const int32_t now = wasmos_sched_ticks();
    if (g_app.frames == 0) {
        g_app.first_tick = now;
    }
    if (!g_app.canvas || g_app.canvas_w != bounds.w || g_app.canvas_h != bounds.h) {
        wasmos_vector_canvas_free(g_app.canvas);
        g_app.canvas = NULL;
        (void)wasmos_vector_canvas_new((uint32_t)bounds.w, (uint32_t)bounds.h, &g_app.canvas);
        g_app.canvas_w = bounds.w;
        g_app.canvas_h = bounds.h;
        if (!g_app.canvas) {
            return;
        }
    }
    const int32_t ms =
        g_app.frames == 0 ? 0 : (int32_t)((now - g_app.first_tick) * 1000 / WASMOS_SCHED_TICK_HZ);
    vello_scene_draw(g_app.canvas, g_app.font, bounds.w, bounds.h, (double)ms / 1000.0);
    const int32_t rendered = wasmos_sched_ticks();
    const uint8_t* px = wasmos_vector_pixels(g_app.canvas);
    ui_canvas_blit(ctx,
                   bounds.x,
                   bounds.y,
                   bounds.w,
                   bounds.h,
                   px,
                   bounds.w * 4,
                   UI_PIXELS_RGBA8_PREMUL,
                   clip);
    const int32_t copied = wasmos_sched_ticks();
    g_app.render_ticks += (uint32_t)(rendered - now);
    g_app.blit_ticks += (uint32_t)(copied - rendered);
    g_app.last_tick = now;
    g_app.last_ms = ms;
    const unsigned long bytes = (unsigned long)bounds.w * (unsigned long)bounds.h * 4u;
    if (g_app.frames == 0) {
        printf("vello_anim: frame 0 %dx%d fnv1a %08x\n",
               (int)bounds.w,
               (int)bounds.h,
               (unsigned)vello_scene_fnv1a(px, bytes));
    }
    g_app.frames++;
    if (g_app.frames_target && g_app.frames >= g_app.frames_target) {
        g_app.last_sum = vello_scene_fnv1a(px, bytes);
        ctx->close_requested = 1;
        return;
    }
    /* The next frame is due interval_ms after this one began. */
    int32_t wait_ms = g_app.interval_ms - (int32_t)((copied - now) * 1000 / WASMOS_SCHED_TICK_HZ);
    if (wait_ms < 0) {
        wait_ms = 0;
    }
    (void)wasmos_sys_event_loop_add_timer(ui_loop(ctx), &g_app.tick, wait_ms, on_tick, NULL);
}

static void on_ready(ui_context_t* ctx, int32_t status, void* user) {
    (void)ctx;
    (void)user;
    if (status != WASMOS_ERR_NONE) {
        printf("vello_anim: window failed status=%d\n", (int)status);
        return;
    }
    printf("vello_anim: window ready\n");
}

int main(int argc, char** argv) {
    const int32_t proc_ep = wasmos_startup_arg(0);
    g_app.frames_target = argc > 1 ? (uint32_t)atoi(argv[1]) : 0u;
    g_app.interval_ms = argc > 2 ? atoi(argv[2]) : 16;
    if (g_app.interval_ms < 0) {
        g_app.interval_ms = 0;
    }

    uint32_t len = 0;
    uint8_t* bytes = read_file(FONT_PATH, &len);
    if (bytes) {
        (void)wasmos_vector_font_new(bytes, len, &g_app.font);
    }
    free(bytes);
    if (!g_app.font) {
        printf("vello_anim: cannot load %s\n", FONT_PATH);
        return 1;
    }
    wasmos_vector_canvas_t* oracle = NULL;
    if (wasmos_vector_canvas_new(WIN_W, WIN_H, &oracle) != WASMOS_ERR_NONE) {
        printf("vello_anim: no canvas\n");
        return 1;
    }
    print_oracle(oracle, g_app.font);
    blit_benchmark(wasmos_vector_pixels(oracle));
    wasmos_vector_canvas_free(oracle);

    if (ui_open(&g_app.ui, proc_ep, WIN_W, WIN_H, on_ready, NULL) != 0) {
        printf("vello_anim: window setup failed\n");
        return 1;
    }
    ui_window_set_title(&g_app.ui, "Vello");
    ui_component_t* root = ui_component_by_id(&g_app.ui, g_app.ui.root_id);
    if (root) {
        root->padding_px = 0;
    }
    const int32_t canvas = ui_component_create_canvas(&g_app.ui);
    ui_component_t* cc = ui_component_by_id(&g_app.ui, canvas);
    if (cc) {
        cc->preferred_h = WIN_H;
    }
    (void)ui_component_set_canvas(&g_app.ui, canvas, on_paint, NULL, NULL);
    (void)ui_component_append_child(&g_app.ui, g_app.ui.root_id, canvas);

    const int32_t rc = ui_run(&g_app.ui);
    wasmos_sys_event_loop_cancel_timer(ui_loop(&g_app.ui), &g_app.tick);
    printf("vello_anim: frames %u elapsed %d render %u blit %u (%d Hz) last t=%d fnv1a %08x\n",
           (unsigned)g_app.frames,
           (int)(g_app.last_tick - g_app.first_tick),
           (unsigned)g_app.render_ticks,
           (unsigned)g_app.blit_ticks,
           (int)WASMOS_SCHED_TICK_HZ,
           (int)g_app.last_ms,
           (unsigned)g_app.last_sum);
    ui_destroy(&g_app.ui);
    wasmos_vector_canvas_free(g_app.canvas);
    wasmos_vector_font_free(g_app.font);
    return rc == 0 ? 0 : 1;
}

#endif
