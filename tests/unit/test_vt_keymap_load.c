/* test_vt_keymap_load.c - the vt's read of its keyboard layout file
 * (src/services/vt/vt_keymap_load.c; contract in vt_keymap_load.h) against a
 * fake libsys fs layer.
 *
 * The layout is read once: a read that loads, or fails on its own, is not
 * read again when fs-manager restarts; a read fs-manager's end stops -- its
 * send refused WASMOS_PEER_GONE or WASMOS_NOMEM, the read ended
 * WASMOS_PEER_GONE, or the read dropped because fs-manager ended -- is read
 * again from the next filesystem reported. */
#include <stdio.h>
#include <string.h>

#include "vt_keymap_load.h"
#include "wasmos_driver_abi.h"

static int g_failures;
static int g_checks;

static void check(int cond, const char* what) {
    g_checks++;
    if (!cond) {
        g_failures++;
        printf("  [FAIL] %s\n", what);
    }
}

/* ---- the fake fs layer: the callback form as wasmos/libsys.h states it ----
 * A send returns g_send_rc; one taken is in flight until fake_end or a
 * cancel, whose callback runs inside the cancel with
 * WASMOS_ERR_CHAN_CANCELLED. */
static int g_sends;
static int32_t g_send_rc;
static wasmos_sys_wasm_fs_request_t* g_req;
static wasmos_sys_wasm_fs_done_fn g_done;
static void* g_user;
static void* g_dst;
static uint32_t g_result_max;
static int g_live;

void wasmos_sys_wasm_fs_request_init(wasmos_sys_wasm_fs_request_t* request) {
    memset(request, 0, sizeof(*request));
}

int32_t wasmos_sys_wasm_fs_path_send_cb(wasmos_sys_event_loop_t* loop,
                                        wasmos_sys_wasm_fs_request_t* request, int32_t fs_endpoint,
                                        uint32_t opcode, const char* path, int32_t flags, void* dst,
                                        uint32_t result_max, wasmos_sys_wasm_fs_done_fn done,
                                        void* user) {
    (void)loop;
    (void)flags;
    check(opcode == FS_IPC_READ_PATH_REQ && path && fs_endpoint >= 0 && !g_live,
          "one READ_PATH at a time to fs-manager");
    g_sends++;
    if (g_send_rc != 0) {
        return g_send_rc;
    }
    g_req = request;
    g_done = done;
    g_user = user;
    g_dst = dst;
    g_result_max = result_max;
    g_live = 1;
    return 0;
}

void wasmos_sys_wasm_fs_request_cancel(wasmos_sys_wasm_fs_request_t* request) {
    if (!g_live || request != g_req) {
        return;
    }
    g_live = 0;
    g_done(g_user, g_req, WASMOS_ERR_CHAN_CANCELLED);
}

/* End the read in flight with `status`, `text` its file on success. */
static void fake_end(int32_t status, const char* text) {
    check(g_live, "a read is in flight to end");
    if (!g_live) {
        return;
    }
    g_live = 0;
    memset(&g_req->reply, 0, sizeof(g_req->reply));
    if (status == 0) {
        const uint32_t n = (uint32_t)strlen(text);
        memcpy(g_dst, text, n < g_result_max ? n : g_result_max);
        g_req->reply.arg0 = (int32_t)n;
    }
    g_done(g_user, g_req, status);
}

/* ---- the layout applied ---- */
static int g_applied;

static int apply(const char* data, uint32_t len) {
    (void)data;
    (void)len;
    g_applied++;
    return 1;
}

#define FS_A 7
#define FS_B 9

static void reset(vt_keymap_load_t* k) {
    g_sends = 0;
    g_send_rc = 0;
    g_live = 0;
    g_applied = 0;
    vt_keymap_load_init(k, (wasmos_sys_event_loop_t*)0, "/boot/system/keymaps/x.kmap", apply);
}

static vt_keymap_load_t g_k;

/* A layout read once is not read again when fs-manager restarts. */
static void test_a_loaded_layout_is_not_read_again(void) {
    reset(&g_k);
    vt_keymap_load_start(&g_k, FS_A);
    fake_end(0, "1e 61 41 00\n");
    check(g_applied == 1, "the layout applied");
    vt_keymap_load_abandon(&g_k);
    vt_keymap_load_start(&g_k, FS_B);
    check(g_sends == 1, "the restarted fs-manager is not asked again");
}

/* A read that fails on its own (the file missing) is final. */
static void test_a_failed_read_is_not_read_again(void) {
    reset(&g_k);
    vt_keymap_load_start(&g_k, FS_A);
    fake_end(WASMOS_ERR_FS_NOT_FOUND, NULL);
    vt_keymap_load_abandon(&g_k);
    vt_keymap_load_start(&g_k, FS_B);
    check(g_sends == 1 && g_applied == 0, "a missing file is not read again");
}

/* A read fs-manager's end ends is read again from the next fs-manager. */
static void test_a_read_ended_peer_gone_is_read_again(void) {
    reset(&g_k);
    vt_keymap_load_start(&g_k, FS_A);
    fake_end(WASMOS_PEER_GONE, NULL);
    vt_keymap_load_abandon(&g_k);
    vt_keymap_load_start(&g_k, FS_B);
    check(g_sends == 2, "the next fs-manager is asked");
    fake_end(0, "1e 61 41 00\n");
    check(g_applied == 1, "and its layout applies");
}

/* A read dropped because fs-manager ended is read again, and the cancelled
 * one applies nothing. */
static void test_a_read_in_flight_at_the_end_is_read_again(void) {
    reset(&g_k);
    vt_keymap_load_start(&g_k, FS_A);
    vt_keymap_load_abandon(&g_k);
    check(!g_live && g_applied == 0, "the read is cancelled, nothing applied");
    vt_keymap_load_start(&g_k, FS_B);
    check(g_sends == 2 && g_live, "the next fs-manager is asked");
}

/* A send refused because fs-manager already ended (WASMOS_PEER_GONE), or for
 * want of memory (WASMOS_NOMEM), leaves the layout unread: the next
 * fs-manager reported is asked. */
static void test_a_send_refused_peer_gone_is_read_again(void) {
    reset(&g_k);
    g_send_rc = WASMOS_PEER_GONE;
    vt_keymap_load_start(&g_k, FS_A);
    g_send_rc = 0;
    vt_keymap_load_abandon(&g_k);
    vt_keymap_load_start(&g_k, FS_B);
    check(g_sends == 2 && g_live, "a send refused PEER_GONE: the next fs-manager is asked");

    reset(&g_k);
    g_send_rc = WASMOS_NOMEM;
    vt_keymap_load_start(&g_k, FS_A);
    g_send_rc = 0;
    vt_keymap_load_start(&g_k, FS_A);
    check(g_sends == 2 && g_live, "a send refused NOMEM: the next report asks again");
}

/* A send refused for any other reason (a path the layer cannot carry) is
 * final. */
static void test_a_send_refused_otherwise_is_final(void) {
    reset(&g_k);
    g_send_rc = WASMOS_ERR_FS_PATH_TOO_LONG;
    vt_keymap_load_start(&g_k, FS_A);
    g_send_rc = 0;
    vt_keymap_load_abandon(&g_k);
    vt_keymap_load_start(&g_k, FS_B);
    check(g_sends == 1, "not asked again");
}

int main(void) {
    printf("test_vt_keymap_load\n");
    test_a_loaded_layout_is_not_read_again();
    test_a_failed_read_is_not_read_again();
    test_a_read_ended_peer_gone_is_read_again();
    test_a_read_in_flight_at_the_end_is_read_again();
    test_a_send_refused_peer_gone_is_read_again();
    test_a_send_refused_otherwise_is_final();
    printf("test_vt_keymap_load: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
