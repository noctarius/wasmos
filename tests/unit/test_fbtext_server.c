/* Host unit test for the FBTEXT server (src/drivers/gpu/framebuffer/
 * fbtext_server.c and render.c).
 *
 * Geometry notify: after a mode change the driver tells the endpoint that
 * attached the blit grid (the vt) the new text grid with
 * FBTEXT_IPC_GEOMETRY_CHANGED, and the vt re-lays its slots out for it
 * (docs/architecture/20, "Runtime Mode Setting").
 *
 * Grid blit: a blit reads no further than the buffer the vt lent, and draws
 * each cell's pixels as wasmos/term_cell.h ("Drawing") specifies -- direct,
 * palette and default colours, bold as the bright palette colour, inverse,
 * dim, underline and strike, and each glyph from the console font: the bold
 * face for bold, any code point it covers, a box for one it does not.
 *
 * fbtext_serve runs against a scripted driver API: ipc_recv hands it the
 * script's messages, then reports an empty queue for a number of loop passes,
 * then an IPC error, which ends the serve loop. ipc_send records every message
 * and refuses the ones a case says to.
 *
 * Each case returns 0 to pass or __LINE__ to fail (test_shuffle.h). */
#include "fbtext_server.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fbtext_internal.h"
#include "test_shuffle.h"
#include "wasmos_driver_abi.h"

#define BOOT_W 1280u
#define BOOT_H 800u
#define SERVER_EP 5u
#define VT_EP 7u
#define GFX_EP 9u
#define SCRIPT_MAX 8
#define SENT_MAX 256

static nd_ipc_message_t g_script[SCRIPT_MAX];
static int g_script_len;
static int g_script_pos;
/* Empty-queue answers left before ipc_recv ends the loop. */
static int g_empty_polls;

typedef struct {
    uint32_t endpoint;
    nd_ipc_message_t msg;
    int rc;
} sent_t;

static sent_t g_sent[SENT_MAX];
static int g_sent_len;
/* GEOMETRY_CHANGED sends to VT_EP still to refuse, and with what. */
static int g_refuse_geometry;
static int g_refuse_rc;

static uint32_t* g_fb_pixels;
/* The vt's grid buffer as the driver maps it, and the size the kernel reports
 * the vt lent (xfer_buffer_borrowed_size). */
static fbtext_blit_cell_t g_grid[FBTEXT_MAX_ROWS * FBTEXT_MAX_COLS];
static uint32_t g_grid_lent = (uint32_t)sizeof(g_grid);

/* Console writes that were not exactly one '\n'-terminated line, and how many
 * writes there were. */
static int g_console_torn;
static int g_console_writes;

static int mock_console_write(const char* ptr, int len) {
    g_console_writes++;
    const char* nl = len > 0 ? memchr(ptr, '\n', (size_t)len) : NULL;
    if (!nl || nl != ptr + len - 1) {
        g_console_torn++;
    }
    return len;
}

static int mock_framebuffer_info(nd_framebuffer_info_t* out) {
    memset(out, 0, sizeof(*out));
    out->framebuffer_base = 0x80000000ull;
    out->framebuffer_size = (uint64_t)BOOT_W * BOOT_H * 4u;
    out->framebuffer_width = BOOT_W;
    out->framebuffer_height = BOOT_H;
    out->framebuffer_stride = BOOT_W;
    return 0;
}

static int mock_framebuffer_set_geometry(uint32_t width, uint32_t height, uint32_t stride) {
    (void)width;
    (void)height;
    (void)stride;
    return 0;
}

static void* mock_xfer_buffer_acquire(uint32_t kind, uint32_t size, uint32_t* out_buffer_id) {
    (void)kind;
    *out_buffer_id = 1;
    if (!g_fb_pixels) {
        g_fb_pixels = calloc(1, size);
    }
    return g_fb_pixels;
}

/* The borrows the server maps, as the native API keeps them: one mapping per
 * borrow at a time (a second map of a mapped borrow is refused, native ABI
 * 19), held until unmapped. */
#define MAPPED_MAX 64
static uint32_t g_mapped[MAPPED_MAX];
static int g_mapped_len;
/* The borrow id the vt's next attach lends; the vt lends a fresh borrow per
 * attach. */
static uint32_t g_next_borrow = 12;

static int mapped_index(uint32_t borrow_id) {
    for (int i = 0; i < g_mapped_len; i++) {
        if (g_mapped[i] == borrow_id) {
            return i;
        }
    }
    return -1;
}

static void* mock_xfer_buffer_map_borrowed(uint32_t kind, uint32_t buffer_id, uint32_t borrow_id) {
    (void)kind;
    (void)buffer_id;
    if (mapped_index(borrow_id) >= 0 || g_mapped_len == MAPPED_MAX) {
        return 0;
    }
    g_mapped[g_mapped_len++] = borrow_id;
    return g_grid;
}

static int mock_xfer_buffer_unmap_borrowed(uint32_t borrow_id) {
    int i = mapped_index(borrow_id);
    if (i < 0) {
        return -1;
    }
    g_mapped[i] = g_mapped[--g_mapped_len];
    return 0;
}

static uint32_t mock_xfer_buffer_borrowed_size(uint32_t borrow_id) {
    (void)borrow_id;
    return g_grid_lent;
}

static int mock_xfer_buffer_borrow(uint32_t grantee_endpoint, uint32_t buffer_id, uint32_t flags) {
    (void)grantee_endpoint;
    (void)buffer_id;
    (void)flags;
    return 0;
}

static int mock_xfer_buffer_release(uint32_t buffer_id) {
    (void)buffer_id;
    return 0;
}

static uint32_t mock_ipc_create_endpoint(void) {
    return SERVER_EP;
}

static uint32_t mock_sched_current_pid(void) {
    return 3;
}

static int mock_console_register_fb(uint32_t context_id, uint32_t endpoint) {
    (void)context_id;
    (void)endpoint;
    return 0;
}

static void mock_proc_notify_ready(void) {}

static uint32_t mock_early_log_size(void) {
    return 0;
}

static void mock_early_log_copy(uint8_t* dst, uint32_t offset, uint32_t len) {
    (void)dst;
    (void)offset;
    (void)len;
}

static void mock_sched_yield(void) {}

static int mock_ipc_wait(uint32_t receiver_context_id, uint32_t endpoint, uint32_t timeout_ms) {
    (void)receiver_context_id;
    (void)endpoint;
    (void)timeout_ms;
    return 0;
}

static int mock_ipc_recv(uint32_t receiver_context_id, uint32_t endpoint, nd_ipc_message_t* out) {
    (void)receiver_context_id;
    (void)endpoint;
    if (g_script_pos < g_script_len) {
        *out = g_script[g_script_pos++];
        return 0; /* ND_IPC_OK */
    }
    if (g_empty_polls > 0) {
        g_empty_polls--;
        return 1; /* ND_IPC_EMPTY */
    }
    return WASMOS_NOENT; /* ends the serve loop */
}

static int mock_ipc_send(uint32_t sender_context_id, uint32_t endpoint,
                         const nd_ipc_message_t* message) {
    (void)sender_context_id;
    int rc = 0;
    if (endpoint == VT_EP && message->type == FBTEXT_IPC_GEOMETRY_CHANGED &&
        g_refuse_geometry > 0) {
        g_refuse_geometry--;
        rc = g_refuse_rc;
    }
    if (g_sent_len < SENT_MAX) {
        g_sent[g_sent_len].endpoint = endpoint;
        g_sent[g_sent_len].msg = *message;
        g_sent[g_sent_len].rc = rc;
        g_sent_len++;
    }
    return rc;
}

static int32_t backend_set_mode(wasmos_driver_api_t* api, uint32_t width, uint32_t height,
                                uint32_t stride) {
    (void)api;
    (void)width;
    (void)height;
    (void)stride;
    return 0;
}

static const fbtext_backend_t g_backend = {"[fbtext-test]", 0, backend_set_mode};

static wasmos_driver_api_t make_api(void) {
    wasmos_driver_api_t api;
    memset(&api, 0, sizeof(api));
    api.abi_magic = WASMOS_NATIVE_ABI_MAGIC;
    api.abi_version = WASMOS_NATIVE_ABI_VERSION;
    api.console_write = mock_console_write;
    api.framebuffer_info = mock_framebuffer_info;
    api.framebuffer_set_geometry = mock_framebuffer_set_geometry;
    api.xfer_buffer_acquire = mock_xfer_buffer_acquire;
    api.xfer_buffer_map_borrowed = mock_xfer_buffer_map_borrowed;
    api.xfer_buffer_unmap_borrowed = mock_xfer_buffer_unmap_borrowed;
    api.xfer_buffer_borrowed_size = mock_xfer_buffer_borrowed_size;
    api.xfer_buffer_borrow = mock_xfer_buffer_borrow;
    api.xfer_buffer_release = mock_xfer_buffer_release;
    api.ipc_create_endpoint = mock_ipc_create_endpoint;
    api.sched_current_pid = mock_sched_current_pid;
    api.console_register_fb = mock_console_register_fb;
    api.proc_notify_ready = mock_proc_notify_ready;
    api.early_log_size = mock_early_log_size;
    api.early_log_copy = mock_early_log_copy;
    api.sched_yield = mock_sched_yield;
    api.ipc_wait = mock_ipc_wait;
    api.ipc_recv = mock_ipc_recv;
    api.ipc_send = mock_ipc_send;
    return api;
}

static nd_ipc_message_t message(uint32_t type, uint32_t source, uint32_t request_id, uint32_t arg0,
                                uint32_t arg1) {
    nd_ipc_message_t m;
    memset(&m, 0, sizeof(m));
    m.type = type;
    m.source = source;
    m.destination = SERVER_EP;
    m.request_id = request_id;
    m.arg0 = arg0;
    m.arg1 = arg1;
    return m;
}

/* The vt attaches its blit grid, then the compositor sets 640x480; the loop
 * then runs `empty_polls` idle passes. */
static void serve_mode_change(int refuse, int refuse_rc, int empty_polls) {
    g_script_len = 0;
    g_script_pos = 0;
    g_script[g_script_len++] = message(FBTEXT_IPC_BLIT_ATTACH_REQ, VT_EP, 0, 11, g_next_borrow++);
    g_script[g_script_len++] = message(FBTEXT_IPC_SET_RESOLUTION_REQ, GFX_EP, 1, 640, 480);
    g_empty_polls = empty_polls;
    g_sent_len = 0;
    g_refuse_geometry = refuse;
    g_refuse_rc = refuse_rc;
    wasmos_driver_api_t api = make_api();
    (void)fbtext_serve(&api, &g_backend);
}

static int geometry_notifies(int* accepted) {
    int attempts = 0;
    *accepted = 0;
    for (int i = 0; i < g_sent_len; i++) {
        if (g_sent[i].endpoint != VT_EP || g_sent[i].msg.type != FBTEXT_IPC_GEOMETRY_CHANGED) {
            continue;
        }
        attempts++;
        if (g_sent[i].rc == 0 && g_sent[i].msg.arg0 == 640u / 8u &&
            g_sent[i].msg.arg1 == 480u / 16u && g_sent[i].msg.source == SERVER_EP) {
            (*accepted)++;
        }
    }
    return attempts;
}

static int mode_change_answered(void) {
    for (int i = 0; i < g_sent_len; i++) {
        if (g_sent[i].endpoint == GFX_EP && g_sent[i].msg.type == FBTEXT_IPC_RESP &&
            g_sent[i].msg.request_id == 1 && g_sent[i].msg.arg0 == 640u &&
            g_sent[i].msg.arg1 == 480u) {
            return 1;
        }
    }
    return 0;
}

static int test_the_vt_is_told_the_new_grid_once(void) {
    serve_mode_change(0, 0, 4);
    int accepted = 0;
    int attempts = geometry_notifies(&accepted);
    if (!mode_change_answered()) {
        return __LINE__;
    }
    return (attempts == 1 && accepted == 1) ? 0 : __LINE__;
}

/* Regression: #607 -- the notify was sent once and a full vt queue refused it,
 * so the vt kept laying its slots out on the boot grid while the driver
 * blitted at the new column count: every text slot drawn after a mode change
 * was sheared across the screen until the next framebuffer bind. */
static int test_a_notify_the_vt_queue_refused_is_delivered_later(void) {
    serve_mode_change(3, WASMOS_FULL, 6);
    int accepted = 0;
    int attempts = geometry_notifies(&accepted);
    if (!mode_change_answered()) {
        return __LINE__;
    }
    /* Three refusals, then one delivery, and nothing after it. */
    return (attempts == 4 && accepted == 1) ? 0 : __LINE__;
}

static int test_a_notify_to_a_gone_vt_is_dropped(void) {
    serve_mode_change(1, WASMOS_NOENT, 4);
    int accepted = 0;
    int attempts = geometry_notifies(&accepted);
    return (attempts == 1 && accepted == 0) ? 0 : __LINE__;
}

/* Regression: #1080 -- the probing and boot-mode lines went out as several
 * console writes, so another CPU's line landed between the pieces
 * ("[framebuffer-ramfb][virtio-rng] function armed for intx\n probing"). */
static int test_every_log_line_is_one_console_write(void) {
    g_console_torn = 0;
    g_console_writes = 0;
    serve_mode_change(0, 0, 2);
    return (g_console_writes > 0 && g_console_torn == 0) ? 0 : __LINE__;
}

/* The boot grid: 1280x800 in 8x16 cells. */
#define BOOT_COLS (BOOT_W / 8u)
#define BOOT_ROWS (BOOT_H / 16u)

/* Every cell of the vt's grid holds `ch` in the default colours. */
static void grid_fill(uint32_t ch) {
    memset(g_grid, 0, sizeof(g_grid));
    for (uint32_t i = 0; i < (uint32_t)(sizeof(g_grid) / sizeof(g_grid[0])); i++) {
        g_grid[i].ch = ch;
    }
}

/* The vt attaches its grid, lent at `lent` bytes, and blits the whole boot
 * grid from it. */
static void serve_blit(uint32_t lent) {
    g_script_len = 0;
    g_script_pos = 0;
    g_script[g_script_len++] = message(FBTEXT_IPC_BLIT_ATTACH_REQ, VT_EP, 0, 11, g_next_borrow++);
    g_script[g_script_len++] = message(FBTEXT_IPC_BLIT_GRID_REQ, VT_EP, 0, BOOT_COLS, BOOT_ROWS);
    g_empty_polls = 1;
    g_sent_len = 0;
    g_refuse_geometry = 0;
    g_grid_lent = lent;
    wasmos_driver_api_t api = make_api();
    (void)fbtext_serve(&api, &g_backend);
    g_grid_lent = (uint32_t)sizeof(g_grid);
}

/* Pixels of the framebuffer that are not the black the server cleared it to. */
static uint32_t inked_pixels(void) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < BOOT_W * BOOT_H; i++) {
        n += g_fb_pixels[i] != 0u;
    }
    return n;
}

static int test_a_blit_inside_the_lent_grid_is_drawn(void) {
    grid_fill('#');
    serve_blit(BOOT_COLS * BOOT_ROWS * (uint32_t)sizeof(fbtext_blit_cell_t));
    return inked_pixels() > 0u ? 0 : __LINE__;
}

/* Regression: #555 -- BLIT_GRID bounded the grid by the screen, not by what
 * the vt lent: a grid buffer shorter than cols x rows cells was read past its
 * mapping, which faults the driver (a ring-0 fault for a native service). A
 * blit that does not fit what was lent draws nothing. */
static int test_a_blit_past_the_lent_grid_draws_nothing(void) {
    grid_fill('#');
    serve_blit(BOOT_COLS * (uint32_t)sizeof(fbtext_blit_cell_t));
    return inked_pixels() == 0u ? 0 : __LINE__;
}

/* The vt attaches a fresh grid `attaches` times -- as it does on every
 * framebuffer bind and after a restart -- and then, with `hangup`, ends. */
static void serve_attaches(int attaches, int hangup) {
    g_script_len = 0;
    g_script_pos = 0;
    for (int i = 0; i < attaches; i++) {
        g_script[g_script_len++] =
            message(FBTEXT_IPC_BLIT_ATTACH_REQ, VT_EP, 0, 11, g_next_borrow++);
    }
    if (hangup) {
        g_script[g_script_len++] = message(WASMOS_IPC_HANGUP, 0xFFFFFFFFu, 0, VT_EP, 0);
    }
    g_empty_polls = 1;
    g_sent_len = 0;
    g_refuse_geometry = 0;
    wasmos_driver_api_t api = make_api();
    (void)fbtext_serve(&api, &g_backend);
}

/* Regression: #1221 -- the server never unmapped a grid it had mapped.
 * A re-attach supersedes the grid the vt attached before, and the server lets
 * go of its mapping: each mapping holds one of the server's
 * ND_BORROW_PER_OWNER_MAX borrowed mappings, so keeping superseded ones would
 * end in an attach the kernel refuses -- and no text at all. */
static int test_a_repeated_attach_holds_one_mapping(void) {
    serve_attaches(5, 0);
    if (g_mapped_len != 1) {
        return __LINE__;
    }
    serve_attaches(3, 0);
    return g_mapped_len == 1 ? 0 : __LINE__;
}

/* Regression: #1221 -- a vt that ended kept its grid mapped in the server.
 * The vt's end ends its grid: the server unmaps it and draws no blit from it. */
static int test_the_vt_hanging_up_releases_its_grid(void) {
    serve_attaches(1, 1);
    if (g_mapped_len != 0) {
        return __LINE__;
    }
    g_script_len = 0;
    g_script_pos = 0;
    grid_fill('#');
    memset(g_fb_pixels, 0, (size_t)BOOT_W * BOOT_H * sizeof(uint32_t));
    g_script[g_script_len++] = message(FBTEXT_IPC_BLIT_GRID_REQ, VT_EP, 0, BOOT_COLS, BOOT_ROWS);
    g_empty_polls = 1;
    g_sent_len = 0;
    wasmos_driver_api_t api = make_api();
    (void)fbtext_serve(&api, &g_backend);
    return inked_pixels() == 0u ? 0 : __LINE__;
}

/* A hangup of an endpoint that attached nothing leaves the grid attached. */
static int test_another_peer_hanging_up_keeps_the_grid(void) {
    serve_attaches(1, 0);
    g_script_len = 0;
    g_script_pos = 0;
    g_script[g_script_len++] = message(WASMOS_IPC_HANGUP, 0xFFFFFFFFu, 0, GFX_EP, 0);
    g_empty_polls = 1;
    wasmos_driver_api_t api = make_api();
    (void)fbtext_serve(&api, &g_backend);
    return g_mapped_len == 1 ? 0 : __LINE__;
}

/* An attach the server cannot map is answered with an error the vt can act
 * on. */
static int test_a_refused_attach_is_answered(void) {
    serve_attaches(1, 0);
    uint32_t held = g_mapped[0];
    g_script_len = 0;
    g_script_pos = 0;
    /* The borrow it already maps: the native API refuses a second mapping. */
    g_script[g_script_len++] = message(FBTEXT_IPC_BLIT_ATTACH_REQ, VT_EP, 41, 11, held);
    g_empty_polls = 1;
    g_sent_len = 0;
    wasmos_driver_api_t api = make_api();
    (void)fbtext_serve(&api, &g_backend);
    for (int i = 0; i < g_sent_len; i++) {
        if (g_sent[i].endpoint == VT_EP && g_sent[i].msg.request_id == 41u) {
            return g_sent[i].msg.type == FBTEXT_IPC_ERROR &&
                           g_sent[i].msg.arg0 == (uint32_t)WASMOS_ERR_GFX_INVALID &&
                           g_mapped_len == 1
                       ? 0
                       : __LINE__;
        }
    }
    return __LINE__;
}

#define PAL(i) (WASMOS_TERM_COLOR_PALETTE | (uint32_t)(i))
#define RGB(rgb) (WASMOS_TERM_COLOR_RGB | (uint32_t)(rgb))

/* The first `n` cells of the boot grid's top row, the rest blank, blitted. */
static void serve_cells(const fbtext_blit_cell_t* cells, uint32_t n) {
    grid_fill(0);
    memcpy(g_grid, cells, n * sizeof(cells[0]));
    serve_blit(BOOT_COLS * BOOT_ROWS * (uint32_t)sizeof(fbtext_blit_cell_t));
}

/* The pixel at (x, y) of top-row cell `col`, 0x00RRGGBB. */
static uint32_t px(uint32_t col, uint32_t x, uint32_t y) {
    return g_fb_pixels[y * BOOT_W + col * 8u + x];
}

/* Whether every pixel of top-row cell `col` is `ink` where `mask` (FONT_H
 * rows, bit 7 leftmost) is set and `paper` where it is clear. */
static int cell_is(uint32_t col, const uint8_t* mask, uint32_t ink, uint32_t paper) {
    for (uint32_t y = 0; y < 16u; y++) {
        for (uint32_t x = 0; x < 8u; x++) {
            uint32_t want = (mask[y] & (0x80u >> x)) ? ink : paper;
            if (px(col, x, y) != want) {
                return 0;
            }
        }
    }
    return 1;
}

static const uint8_t g_no_pixels[16] = {0};

static int test_direct_palette_and_default_colours_are_drawn(void) {
    const fbtext_blit_cell_t cells[] = {
        {'A', RGB(0x123456u), RGB(0x654321u), 0, 0},
        {'A', PAL(1), PAL(4), 0, 0},
        {'A', WASMOS_TERM_COLOR_DEFAULT, WASMOS_TERM_COLOR_DEFAULT, 0, 0},
        {'A', 0x7F000001u, 0x7F000001u, 0, 0},
    };
    serve_cells(cells, 4);
    const uint8_t* a = fbtext_glyph('A', WASMOS_TERM_STYLE_REGULAR);
    if (!cell_is(0, a, 0x123456u, 0x654321u)) {
        return __LINE__;
    }
    /* ANSI order: palette 1 is red, 4 is blue. */
    if (!cell_is(1, a, 0xAA0000u, 0x0000AAu)) {
        return __LINE__;
    }
    if (!cell_is(2, a, FBTEXT_DEFAULT_FG_RGB, FBTEXT_DEFAULT_BG_RGB)) {
        return __LINE__;
    }
    /* An unknown tag is drawn as the field's default. */
    return cell_is(3, a, FBTEXT_DEFAULT_FG_RGB, FBTEXT_DEFAULT_BG_RGB) ? 0 : __LINE__;
}

static int test_bold_is_the_bright_palette_colour(void) {
    const fbtext_blit_cell_t cells[] = {
        {'A', PAL(1), PAL(1), WASMOS_TERM_ATTR_BOLD, 0},
        {'A', PAL(9), PAL(0), WASMOS_TERM_ATTR_BOLD, 0},
        {'A', RGB(0x112233u), PAL(0), WASMOS_TERM_ATTR_BOLD, 0},
        {'A', WASMOS_TERM_COLOR_DEFAULT, PAL(0), WASMOS_TERM_ATTR_BOLD, 0},
    };
    serve_cells(cells, 4);
    const uint8_t* a = fbtext_glyph('A', WASMOS_TERM_STYLE_BOLD);
    /* Red 1 becomes light red 9 in the foreground only. */
    if (!cell_is(0, a, 0xFF5555u, 0xAA0000u)) {
        return __LINE__;
    }
    if (!cell_is(1, a, 0xFF5555u, 0x000000u)) {
        return __LINE__;
    }
    if (!cell_is(2, a, 0x112233u, 0x000000u)) {
        return __LINE__;
    }
    return cell_is(3, a, FBTEXT_DEFAULT_FG_RGB, 0x000000u) ? 0 : __LINE__;
}

static int test_inverse_swaps_and_dim_fades_the_glyph(void) {
    const fbtext_blit_cell_t cells[] = {
        {'A', PAL(1), PAL(4), WASMOS_TERM_ATTR_INVERSE, 0},
        {'A', RGB(0xFFFFFFu), RGB(0x000000u), WASMOS_TERM_ATTR_DIM, 0},
        {'A', RGB(0x204060u), RGB(0xA0C0E0u), WASMOS_TERM_ATTR_DIM | WASMOS_TERM_ATTR_INVERSE, 0},
        {'A', PAL(2), PAL(0), WASMOS_TERM_ATTR_BLINK, 0},
    };
    serve_cells(cells, 4);
    const uint8_t* a = fbtext_glyph('A', WASMOS_TERM_STYLE_REGULAR);
    if (!cell_is(0, a, 0x0000AAu, 0xAA0000u)) {
        return __LINE__;
    }
    if (!cell_is(1, a, 0x7F7F7Fu, 0x000000u)) {
        return __LINE__;
    }
    /* Inverse first: the glyph is the background colour, faded towards the
     * foreground colour now behind it. */
    if (!cell_is(2, a, 0x6080A0u, 0x204060u)) {
        return __LINE__;
    }
    /* Blink is drawn steady. */
    return cell_is(3, a, 0x00AA00u, 0x000000u) ? 0 : __LINE__;
}

static int test_underline_and_strike_cross_the_cell(void) {
    const fbtext_blit_cell_t cells[] = {
        {' ', RGB(0x00FF00u), PAL(0), WASMOS_TERM_ATTR_UNDERLINE, 0},
        {' ', RGB(0x00FF00u), PAL(0), WASMOS_TERM_ATTR_STRIKE, 0},
        {'_', RGB(0x00FF00u), PAL(0), 0, 0},
        {'-', RGB(0x00FF00u), PAL(0), 0, 0},
        {' ', PAL(4), PAL(2), WASMOS_TERM_ATTR_UNDERLINE | WASMOS_TERM_ATTR_INVERSE, 0},
    };
    serve_cells(cells, 5);
    uint8_t under[16] = {0};
    uint8_t strike[16] = {0};
    under[FBTEXT_UNDERLINE_ROW] = 0xFFu;
    strike[FBTEXT_STRIKE_ROW] = 0xFFu;
    if (!cell_is(0, under, 0x00FF00u, 0x000000u) || !cell_is(1, strike, 0x00FF00u, 0x000000u)) {
        return __LINE__;
    }
    /* The lines sit on the rows of the font's own '_' and '-'. */
    for (uint32_t x = 1; x < 7u; x++) {
        if (px(2, x, FBTEXT_UNDERLINE_ROW) != 0x00FF00u ||
            px(3, x, FBTEXT_STRIKE_ROW) != 0x00FF00u) {
            return __LINE__;
        }
    }
    /* A decoration is drawn in the glyph colour, after inverse. */
    return cell_is(4, under, 0x00AA00u, 0x0000AAu) ? 0 : __LINE__;
}

/* Glyphs of the console font (font_console16.h, derived from Terminus Font
 * 4.49.1's ter-u16n and ter-u16b), copied from those BDF faces so the cases
 * do not read the table under test. */
static const uint8_t g_regular_o_umlaut[16] = {
    0x00, 0x00, 0x24, 0x24, 0x00, 0x3c, 0x42, 0x42, 0x42, 0x42, 0x42, 0x3c, 0x00, 0x00, 0x00, 0x00};
static const uint8_t g_regular_zhe[16] = {
    0x00, 0x00, 0x92, 0x92, 0x92, 0x54, 0x38, 0x54, 0x92, 0x92, 0x92, 0x92, 0x00, 0x00, 0x00, 0x00};
static const uint8_t g_regular_euro[16] = {
    0x00, 0x00, 0x00, 0x1c, 0x22, 0x40, 0xf8, 0x40, 0xf8, 0x40, 0x22, 0x1c, 0x00, 0x00, 0x00, 0x00};
static const uint8_t g_regular_a[16] = {
    0x00, 0x00, 0x3c, 0x42, 0x42, 0x42, 0x42, 0x7e, 0x42, 0x42, 0x42, 0x42, 0x00, 0x00, 0x00, 0x00};
static const uint8_t g_bold_a[16] = {
    0x00, 0x00, 0x7c, 0xc6, 0xc6, 0xc6, 0xc6, 0xfe, 0xc6, 0xc6, 0xc6, 0xc6, 0x00, 0x00, 0x00, 0x00};
static const uint8_t g_bold_o_umlaut[16] = {
    0x00, 0x00, 0x6c, 0x6c, 0x00, 0x7c, 0xc6, 0xc6, 0xc6, 0xc6, 0xc6, 0x7c, 0x00, 0x00, 0x00, 0x00};
static const uint8_t g_regular_box[16] = {
    0x00, 0x00, 0x7e, 0x42, 0x42, 0x42, 0x42, 0x42, 0x42, 0x42, 0x42, 0x7e, 0x00, 0x00, 0x00, 0x00};
static const uint8_t g_bold_box[16] = {
    0x00, 0x00, 0xfe, 0xc6, 0xc6, 0xc6, 0xc6, 0xc6, 0xc6, 0xc6, 0xc6, 0xfe, 0x00, 0x00, 0x00, 0x00};

/* Regression: #1231 -- the console font held printable ASCII only, so every
 * other code point -- the ö a German keyboard types, Cyrillic, the euro
 * sign -- was drawn as a space. */
static int test_latin1_cyrillic_and_the_euro_sign_have_glyphs(void) {
    const fbtext_blit_cell_t cells[] = {
        {0x00F6u, PAL(7), PAL(0), 0, 0},
        {0x0416u, PAL(7), PAL(0), 0, 0},
        {0x20ACu, PAL(7), PAL(0), 0, 0},
        {'A', PAL(7), PAL(0), 0, 0},
    };
    serve_cells(cells, 4);
    if (!cell_is(0, g_regular_o_umlaut, 0xAAAAAAu, 0x000000u)) {
        return __LINE__;
    }
    if (!cell_is(1, g_regular_zhe, 0xAAAAAAu, 0x000000u)) {
        return __LINE__;
    }
    if (!cell_is(2, g_regular_euro, 0xAAAAAAu, 0x000000u)) {
        return __LINE__;
    }
    return cell_is(3, g_regular_a, 0xAAAAAAu, 0x000000u) ? 0 : __LINE__;
}

/* Bold text is drawn in the bold face and, for a palette colour, in its
 * bright variant (wasmos/term_cell.h, "Drawing"); italic has no face of its
 * own and draws the regular or the bold glyph. */
static int test_bold_draws_the_bold_face(void) {
    const fbtext_blit_cell_t cells[] = {
        {'A', PAL(7), PAL(0), WASMOS_TERM_ATTR_BOLD, 0},
        {0x00F6u, PAL(7), PAL(0), WASMOS_TERM_ATTR_BOLD, 0},
        {'A', PAL(7), PAL(0), WASMOS_TERM_ATTR_ITALIC, 0},
        {'A', PAL(7), PAL(0), WASMOS_TERM_ATTR_ITALIC | WASMOS_TERM_ATTR_BOLD, 0},
    };
    serve_cells(cells, 4);
    if (!cell_is(0, g_bold_a, 0xFFFFFFu, 0x000000u)) {
        return __LINE__;
    }
    if (!cell_is(1, g_bold_o_umlaut, 0xFFFFFFu, 0x000000u)) {
        return __LINE__;
    }
    if (!cell_is(2, g_regular_a, 0xAAAAAAu, 0x000000u)) {
        return __LINE__;
    }
    return cell_is(3, g_bold_a, 0xFFFFFFu, 0x000000u) ? 0 : __LINE__;
}

/* A code point no face has a glyph for is drawn as the face's U+FFFD box, so
 * it shows rather than vanishing; an empty cell (code point 0) and control
 * characters are blank. */
static int test_a_code_point_without_a_glyph_is_a_box(void) {
    const fbtext_blit_cell_t cells[] = {
        {0x4E2Du, PAL(7), PAL(0), 0, 0},
        {0x1F600u, PAL(7), PAL(0), WASMOS_TERM_ATTR_BOLD, 0},
        {0, PAL(7), PAL(0), 0, 0},
        {0x07u, PAL(7), PAL(0), 0, 0},
    };
    serve_cells(cells, 4);
    if (!cell_is(0, g_regular_box, 0xAAAAAAu, 0x000000u)) {
        return __LINE__;
    }
    if (!cell_is(1, g_bold_box, 0xFFFFFFu, 0x000000u)) {
        return __LINE__;
    }
    if (!cell_is(2, g_no_pixels, 0xAAAAAAu, 0x000000u)) {
        return __LINE__;
    }
    return cell_is(3, g_no_pixels, 0xAAAAAAu, 0x000000u) ? 0 : __LINE__;
}

int main(void) {
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_every_log_line_is_one_console_write),
        WASMOS_TEST_CASE(test_the_vt_is_told_the_new_grid_once),
        WASMOS_TEST_CASE(test_a_notify_the_vt_queue_refused_is_delivered_later),
        WASMOS_TEST_CASE(test_a_notify_to_a_gone_vt_is_dropped),
        WASMOS_TEST_CASE(test_a_blit_inside_the_lent_grid_is_drawn),
        WASMOS_TEST_CASE(test_a_blit_past_the_lent_grid_draws_nothing),
        WASMOS_TEST_CASE(test_a_repeated_attach_holds_one_mapping),
        WASMOS_TEST_CASE(test_the_vt_hanging_up_releases_its_grid),
        WASMOS_TEST_CASE(test_another_peer_hanging_up_keeps_the_grid),
        WASMOS_TEST_CASE(test_a_refused_attach_is_answered),
        WASMOS_TEST_CASE(test_direct_palette_and_default_colours_are_drawn),
        WASMOS_TEST_CASE(test_bold_is_the_bright_palette_colour),
        WASMOS_TEST_CASE(test_inverse_swaps_and_dim_fades_the_glyph),
        WASMOS_TEST_CASE(test_underline_and_strike_cross_the_cell),
        WASMOS_TEST_CASE(test_latin1_cyrillic_and_the_euro_sign_have_glyphs),
        WASMOS_TEST_CASE(test_bold_draws_the_bold_face),
        WASMOS_TEST_CASE(test_a_code_point_without_a_glyph_is_a_box),
    };
    int rc = wasmos_test_run_all(cases, (int)(sizeof(cases) / sizeof(cases[0])));
    free(g_fb_pixels);
    if (rc != 0) {
        return 1;
    }
    printf("test_fbtext_server: ok\n");
    return 0;
}
