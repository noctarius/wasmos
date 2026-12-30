/* test_vt_keymap_load.c - the vt's reads of its keyboard layout
 * (src/services/vt/vt_keymap_load.c; contract in vt_keymap_load.h) against a
 * fake libsys fs layer.
 *
 * Boot selection: the configuration names the layout; a configuration that is
 * missing, names none, cannot be parsed, or names a layout not installed
 * selects the default; a malformed layout keeps the built-in. The selection is
 * made once: one that loads, or fails on its own, is not made again when
 * fs-manager restarts; one fs-manager's end stops -- a send refused
 * WASMOS_PEER_GONE or WASMOS_NOMEM, a read ended WASMOS_PEER_GONE, or a read
 * dropped because fs-manager ended -- is made again from the next filesystem.
 *
 * Switch: refused before the boot selection, while a read is in flight and
 * for an invalid name; otherwise reports the rows, NOT_INSTALLED, MALFORMED
 * or PEER_GONE once the read ends, and keeps the active layout on failure. */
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
static char g_path[128];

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
    snprintf(g_path, sizeof(g_path), "%s", path ? path : "");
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

/* End the read in flight with `status`; on success the file is `n` bytes of
 * `text`, of which READ_PATH returns at most result_max. */
static void fake_end_n(int32_t status, const char* text, uint32_t n) {
    check(g_live, "a read is in flight to end");
    if (!g_live) {
        return;
    }
    g_live = 0;
    memset(&g_req->reply, 0, sizeof(g_req->reply));
    if (status == 0) {
        const uint32_t got = n < g_result_max ? n : g_result_max;
        memcpy(g_dst, text, got);
        g_req->reply.arg0 = (int32_t)got;
    }
    g_done(g_user, g_req, status);
}

static void fake_end(int32_t status, const char* text) {
    fake_end_n(status, text, text ? (uint32_t)strlen(text) : 0u);
}

/* Whether the read in flight is of `path`. */
static int reading(const char* path) {
    return g_live && strcmp(g_path, path) == 0;
}

/* ---- the layout applied and switches reported ----
 * apply returns the rows the fake file has: a file starting "bad" has none. */
static int g_applied;
static int g_switches;
static int32_t g_switch_status;
static int g_switch_rows;

static int apply(const char* data, uint32_t len) {
    if (len >= 3u && memcmp(data, "bad", 3) == 0) {
        return 0;
    }
    g_applied++;
    return 5;
}

static void switched(void* user, int32_t status, int rows) {
    check(user == (void*)&g_switches, "the switch hook gets its user pointer");
    g_switches++;
    g_switch_status = status;
    g_switch_rows = rows;
}

#define FS_A 7
#define FS_B 9

#define CONFIG VT_KEYMAP_CONFIG_PATH
#define MAP_X VT_KEYMAP_DIR "/x.kmap"
#define MAP_DE VT_KEYMAP_DIR "/de-nodeadkeys.kmap"
#define MAP_FR VT_KEYMAP_DIR "/fr.kmap"
#define ROW "1e 61 41 00\n"

static vt_keymap_load_t g_k;

static void reset(void) {
    g_sends = 0;
    g_send_rc = 0;
    g_live = 0;
    g_applied = 0;
    g_switches = 0;
    g_switch_status = 1;
    g_switch_rows = -1;
    vt_keymap_load_init(&g_k, (wasmos_sys_event_loop_t*)0, "x", apply, switched, &g_switches);
}

/* Boot: the configuration is read first, and its layout loaded. */
static void test_the_configured_layout_loads(void) {
    reset();
    check(strcmp(vt_keymap_load_active(&g_k), VT_KEYMAP_BUILTIN) == 0,
          "the built-in decodes before anything is read");
    vt_keymap_load_start(&g_k, FS_A);
    check(reading(CONFIG), "the configuration is read first");
    fake_end(0, "# keyboard\nlayout de-nodeadkeys\n");
    check(reading(MAP_DE), "then the layout it names");
    fake_end(0, ROW);
    check(g_applied == 1 && strcmp(vt_keymap_load_active(&g_k), "de-nodeadkeys") == 0,
          "it applies and is the active layout");
    check(g_switches == 0, "a boot selection reports no switch");
}

/* Boot: every configuration that names no usable layout selects the default. */
static void test_the_default_follows_a_configuration_without_a_layout(void) {
    static const struct {
        int32_t status;
        const char* text;
        const char* what;
    } cases[] = {
        {WASMOS_ERR_FS_NOT_FOUND, NULL, "a missing configuration"},
        {0, "# only comments\n\n", "a configuration naming no layout"},
        {0, "", "an empty configuration"},
        /* fs-manager's answer to READ_PATH of an empty file (#1241). */
        {WASMOS_ERR_FS_RANGE, NULL, "an empty configuration read as fs.RANGE"},
        {0, "language de\n", "a configuration that is not a layout line"},
        {0, "layout ../../x\n", "a configuration naming an invalid layout"},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        reset();
        vt_keymap_load_start(&g_k, FS_A);
        fake_end(cases[i].status, cases[i].text);
        check(reading(MAP_X), cases[i].what);
        fake_end(0, ROW);
        check(strcmp(vt_keymap_load_active(&g_k), "x") == 0, "the default is active");
    }
}

/* Boot: a configured layout that is not installed selects the default. */
static void test_a_layout_not_installed_selects_the_default(void) {
    reset();
    vt_keymap_load_start(&g_k, FS_A);
    fake_end(0, "layout fr\n");
    check(reading(MAP_FR), "the configured layout is read");
    fake_end(WASMOS_ERR_FS_NOT_FOUND, NULL);
    check(reading(MAP_X), "then the default");
    fake_end(0, ROW);
    check(g_applied == 1 && strcmp(vt_keymap_load_active(&g_k), "x") == 0, "the default applies");
}

/* Boot: a malformed layout keeps the built-in, the default as well; a layout
 * longer than VT_KEYMAP_MAX is malformed and never applied. */
static void test_a_malformed_layout_keeps_the_builtin(void) {
    reset();
    vt_keymap_load_start(&g_k, FS_A);
    fake_end(0, "layout de-nodeadkeys\n");
    fake_end(0, "bad\n");
    check(!g_live && g_applied == 0, "no default is read after a malformed layout");
    check(strcmp(vt_keymap_load_active(&g_k), VT_KEYMAP_BUILTIN) == 0, "the built-in stays");

    static char big[VT_KEYMAP_MAX + 64u];
    for (size_t i = 0; i < sizeof(big); ++i) {
        big[i] = (i % 12u == 11u) ? '\n' : "1e 61 41 00\n"[i % 12u];
    }
    reset();
    vt_keymap_load_start(&g_k, FS_A);
    fake_end(WASMOS_ERR_FS_NOT_FOUND, NULL);
    check(g_result_max > VT_KEYMAP_MAX, "a layout is read one byte past VT_KEYMAP_MAX");
    fake_end_n(0, big, (uint32_t)sizeof(big));
    check(g_applied == 0 && strcmp(vt_keymap_load_active(&g_k), VT_KEYMAP_BUILTIN) == 0,
          "a layout longer than VT_KEYMAP_MAX is not applied");
}

/* Boot: the default's own file missing keeps the built-in, and is final. */
static void test_a_missing_default_keeps_the_builtin(void) {
    reset();
    vt_keymap_load_start(&g_k, FS_A);
    fake_end(WASMOS_ERR_FS_NOT_FOUND, NULL);
    fake_end(WASMOS_ERR_FS_NOT_FOUND, NULL);
    check(!g_live && strcmp(vt_keymap_load_active(&g_k), VT_KEYMAP_BUILTIN) == 0,
          "the built-in stays");
    vt_keymap_load_abandon(&g_k);
    vt_keymap_load_start(&g_k, FS_B);
    check(g_sends == 2, "the restarted fs-manager is not asked again");
}

/* A selection made once is not made again when fs-manager restarts. */
static void test_a_loaded_layout_is_not_read_again(void) {
    reset();
    vt_keymap_load_start(&g_k, FS_A);
    fake_end(WASMOS_ERR_FS_NOT_FOUND, NULL);
    fake_end(0, ROW);
    check(g_applied == 1, "the layout applied");
    vt_keymap_load_abandon(&g_k);
    vt_keymap_load_start(&g_k, FS_B);
    check(g_sends == 2, "the restarted fs-manager is not asked again");
}

/* A read fs-manager's end ends -- the configuration's or the layout's -- is
 * made again, from the configuration, from the next fs-manager. */
static void test_a_read_ended_peer_gone_is_read_again(void) {
    reset();
    vt_keymap_load_start(&g_k, FS_A);
    fake_end(WASMOS_PEER_GONE, NULL);
    vt_keymap_load_start(&g_k, FS_B);
    check(reading(CONFIG), "the configuration's read: the next fs-manager is asked");

    reset();
    vt_keymap_load_start(&g_k, FS_A);
    fake_end(0, "layout de-nodeadkeys\n");
    fake_end(WASMOS_PEER_GONE, NULL);
    check(!g_live, "nothing is read from the ended fs-manager");
    vt_keymap_load_start(&g_k, FS_B);
    check(reading(CONFIG), "the layout's read: the next fs-manager is asked from the start");
    fake_end(0, "layout de-nodeadkeys\n");
    fake_end(0, ROW);
    check(g_applied == 1, "and its layout applies");
}

/* A read dropped because fs-manager ended is made again, and the cancelled
 * one applies nothing. */
static void test_a_read_in_flight_at_the_end_is_read_again(void) {
    reset();
    vt_keymap_load_start(&g_k, FS_A);
    fake_end(0, "layout de-nodeadkeys\n");
    vt_keymap_load_abandon(&g_k);
    check(!g_live && g_applied == 0, "the read is cancelled, nothing applied");
    vt_keymap_load_start(&g_k, FS_B);
    check(g_sends == 3 && reading(CONFIG), "the next fs-manager is asked");
}

/* A send refused because fs-manager already ended (WASMOS_PEER_GONE), or for
 * want of memory (WASMOS_NOMEM), leaves the selection unmade. */
static void test_a_send_refused_peer_gone_is_read_again(void) {
    reset();
    g_send_rc = WASMOS_PEER_GONE;
    vt_keymap_load_start(&g_k, FS_A);
    g_send_rc = 0;
    vt_keymap_load_abandon(&g_k);
    vt_keymap_load_start(&g_k, FS_B);
    check(g_sends == 2 && g_live, "a send refused PEER_GONE: the next fs-manager is asked");

    reset();
    g_send_rc = WASMOS_NOMEM;
    vt_keymap_load_start(&g_k, FS_A);
    g_send_rc = 0;
    vt_keymap_load_start(&g_k, FS_A);
    check(g_sends == 2 && g_live, "a send refused NOMEM: the next report asks again");
}

/* A configuration read refused for any other reason selects the default; a
 * layout read refused so keeps the built-in, and is final. */
static void test_a_send_refused_otherwise(void) {
    reset();
    g_send_rc = WASMOS_ERR_FS_PATH_TOO_LONG;
    vt_keymap_load_start(&g_k, FS_A);
    check(g_sends == 2 && strcmp(g_path, MAP_X) == 0, "the default is tried after the config");
    g_send_rc = 0;
    vt_keymap_load_abandon(&g_k);
    vt_keymap_load_start(&g_k, FS_B);
    check(g_sends == 2 && !g_live, "not asked again");
}

/* A switch reads the named layout, applies it and reports its rows. */
static void test_a_switch_applies_and_reports(void) {
    reset();
    check(vt_keymap_load_switch(&g_k, FS_A, "fr", 2) == WASMOS_ERR_FS_NOT_READY,
          "a switch before the boot selection is refused FS_NOT_READY");
    vt_keymap_load_start(&g_k, FS_A);
    check(vt_keymap_load_switch(&g_k, FS_A, "fr", 2) == WASMOS_ERR_VT_KEYMAP_BUSY,
          "a switch while the boot selection reads is refused BUSY");
    fake_end(WASMOS_ERR_FS_NOT_FOUND, NULL);
    fake_end(0, ROW);
    check(vt_keymap_load_switch(&g_k, FS_A, "fr/../x", 7) == WASMOS_ERR_VT_KEYMAP_BAD_NAME,
          "an invalid name is refused BAD_NAME");
    check(g_sends == 2, "and nothing is read for it");
    check(vt_keymap_load_switch(&g_k, FS_A, "fr", 2) == 0 && reading(MAP_FR),
          "a switch reads the named layout");
    check(g_switches == 0, "and reports nothing before the read ends");
    check(vt_keymap_load_switch(&g_k, FS_A, "de", 2) == WASMOS_ERR_VT_KEYMAP_BUSY,
          "a second switch while one reads is refused BUSY");
    fake_end(0, ROW);
    check(g_switches == 1 && g_switch_status == 0 && g_switch_rows == 5,
          "the switch reports the rows applied");
    check(strcmp(vt_keymap_load_active(&g_k), "fr") == 0, "and the layout is active");
}

/* A failed switch reports why and keeps the active layout. */
static void test_a_failed_switch_keeps_the_layout(void) {
    reset();
    vt_keymap_load_start(&g_k, FS_A);
    fake_end(WASMOS_ERR_FS_NOT_FOUND, NULL);
    fake_end(0, ROW);

    check(vt_keymap_load_switch(&g_k, FS_A, "fr", 2) == 0, "a switch to fr");
    fake_end(WASMOS_ERR_FS_NOT_FOUND, NULL);
    check(g_switches == 1 && g_switch_status == WASMOS_ERR_VT_KEYMAP_NOT_INSTALLED,
          "a layout not installed reports NOT_INSTALLED");
    check(!g_live, "and nothing else is read");

    check(vt_keymap_load_switch(&g_k, FS_A, "fr", 2) == 0, "a switch to a malformed fr");
    fake_end(0, "bad\n");
    check(g_switches == 2 && g_switch_status == WASMOS_ERR_VT_KEYMAP_MALFORMED,
          "a malformed layout reports MALFORMED");

    check(vt_keymap_load_switch(&g_k, FS_A, "fr", 2) == 0, "a switch fs-manager's end stops");
    vt_keymap_load_abandon(&g_k);
    check(g_switches == 3 && g_switch_status == WASMOS_PEER_GONE, "reports PEER_GONE");
    vt_keymap_load_start(&g_k, FS_B);
    check(!g_live, "a switch is not made again from the next fs-manager");

    check(vt_keymap_load_switch(&g_k, FS_B, "fr", 2) == 0, "a switch whose read ends PEER_GONE");
    fake_end(WASMOS_PEER_GONE, NULL);
    check(g_switches == 4 && g_switch_status == WASMOS_PEER_GONE, "reports PEER_GONE");

    g_send_rc = WASMOS_PEER_GONE;
    check(vt_keymap_load_switch(&g_k, FS_B, "fr", 2) == WASMOS_PEER_GONE,
          "a refused send is the switch's refusal");
    g_send_rc = 0;
    check(g_switches == 4, "and reports nothing more");
    check(strcmp(vt_keymap_load_active(&g_k), "x") == 0 && g_applied == 1,
          "the active layout stays through every failure");
    check(vt_keymap_load_switch(&g_k, FS_B, "fr", 2) == 0, "a switch after them reads again");
}

/* The active name is the file's own spelling when it matches the name asked
 * for ignoring case (a FAT lookup), else the name asked for. */
static void test_the_active_name_is_the_files_spelling(void) {
    reset();
    vt_keymap_load_start(&g_k, FS_A);
    fake_end(0, "layout de-t3\n");
    check(reading(VT_KEYMAP_DIR "/de-t3.kmap"), "the configured spelling is looked up");
    fake_end(0, "name de-T3\n" ROW);
    check(strcmp(vt_keymap_load_active(&g_k), "de-T3") == 0, "boot: the file's spelling");

    check(vt_keymap_load_switch(&g_k, FS_A, "US", 2) == 0, "a switch to US");
    fake_end(0, "name us\n" ROW);
    check(g_switch_status == 0 && strcmp(vt_keymap_load_active(&g_k), "us") == 0,
          "switch: the file's spelling");

    check(vt_keymap_load_switch(&g_k, FS_A, "fr", 2) == 0, "a switch to a file naming another");
    fake_end(0, "name other\n" ROW);
    check(strcmp(vt_keymap_load_active(&g_k), "fr") == 0, "a different name line is not taken");

    check(vt_keymap_load_switch(&g_k, FS_A, "de", 2) == 0, "a switch to a file naming none");
    fake_end(0, ROW);
    check(strcmp(vt_keymap_load_active(&g_k), "de") == 0, "the name asked for");
}

int main(void) {
    printf("test_vt_keymap_load\n");
    test_the_configured_layout_loads();
    test_the_default_follows_a_configuration_without_a_layout();
    test_a_layout_not_installed_selects_the_default();
    test_a_malformed_layout_keeps_the_builtin();
    test_a_missing_default_keeps_the_builtin();
    test_a_loaded_layout_is_not_read_again();
    test_a_read_ended_peer_gone_is_read_again();
    test_a_read_in_flight_at_the_end_is_read_again();
    test_a_send_refused_peer_gone_is_read_again();
    test_a_send_refused_otherwise();
    test_a_switch_applies_and_reports();
    test_a_failed_switch_keeps_the_layout();
    test_the_active_name_is_the_files_spelling();
    printf("test_vt_keymap_load: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
