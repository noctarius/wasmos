/* Host unit test for the FBTEXT server's geometry notify
 * (src/drivers/gpu/framebuffer/fbtext_server.c): after a mode change the
 * driver tells the endpoint that attached the blit grid (the vt) the new text
 * grid with FBTEXT_IPC_GEOMETRY_CHANGED, and the vt re-lays its slots out for
 * it (docs/architecture/20, "Runtime Mode Setting").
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

static void* mock_xfer_buffer_map_borrowed(uint32_t kind, uint32_t buffer_id, uint32_t borrow_id) {
    (void)kind;
    (void)buffer_id;
    (void)borrow_id;
    return g_grid;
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
    g_script[g_script_len++] = message(FBTEXT_IPC_BLIT_ATTACH_REQ, VT_EP, 0, 11, 12);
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
    for (uint32_t i = 0; i < (uint32_t)(sizeof(g_grid) / sizeof(g_grid[0])); i++) {
        memset(&g_grid[i], 0, sizeof(g_grid[i]));
        g_grid[i].ch = ch;
        g_grid[i].fg = FBTEXT_DEFAULT_FG;
        g_grid[i].bg = FBTEXT_DEFAULT_BG;
    }
}

/* The vt attaches its grid, lent at `lent` bytes, and blits the whole boot
 * grid from it. */
static void serve_blit(uint32_t lent) {
    g_script_len = 0;
    g_script_pos = 0;
    g_script[g_script_len++] = message(FBTEXT_IPC_BLIT_ATTACH_REQ, VT_EP, 0, 11, 12);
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

int main(void) {
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_every_log_line_is_one_console_write),
        WASMOS_TEST_CASE(test_the_vt_is_told_the_new_grid_once),
        WASMOS_TEST_CASE(test_a_notify_the_vt_queue_refused_is_delivered_later),
        WASMOS_TEST_CASE(test_a_notify_to_a_gone_vt_is_dropped),
        WASMOS_TEST_CASE(test_a_blit_inside_the_lent_grid_is_drawn),
        WASMOS_TEST_CASE(test_a_blit_past_the_lent_grid_draws_nothing),
    };
    int rc = wasmos_test_run_all(cases, (int)(sizeof(cases) / sizeof(cases[0])));
    free(g_fb_pixels);
    if (rc != 0) {
        return 1;
    }
    printf("test_fbtext_server: ok\n");
    return 0;
}
