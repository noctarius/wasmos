/* Host unit test for the workbench's app scan (src/services/workbench/app_scan.c).
 *
 * The scan walks a search path through fs-manager without blocking: CHDIR and
 * chunked READDIR per directory, OPEN / READ / CLOSE per package, CHDIR back to
 * the root. These cases run it against a fake filesystem that answers each
 * request through the scan's own event loop, and pin what it lists, how it
 * reads a package in chunks, what it skips, how it treats fs-manager's cap on
 * its requests in flight (WASMOS_ERR_FS_CLIENT_INFLIGHT, retried), a final
 * WASMOS_ERR_FS_BUSY and a silent filesystem, and that it leaves the root as
 * the working directory and its transfer buffer released however it ends. The desktop cases pin the
 * desktop directory's listing: every visible entry, directories marked, its
 * packages read into a catalog of their own, a missing directory empty, and
 * a symbolic link a directory when the STAT that follows it finds one. The
 * drop cases pin a scan whose search path is no longer wanted: it asks about
 * nothing more of it, closes what it opened and still lists the desktop.
 *
 * The fake transport records every send; pump() answers them in order. The
 * transfer buffer is host memory whose size the case chooses, so listings and
 * package prefixes span several requests. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cbor.h"
#include "test_shuffle.h"

#include "app_scan.h"
#include "wasmos/wap_meta.h"

static int g_failures;
static int g_checks;

static void expect(int cond, const char* what) {
    g_checks++;
    if (!cond) {
        g_failures++;
        printf("[fail] %s\n", what);
    }
}

/* ---- the fake transfer buffer ------------------------------------------------- */

#define BUFFER_ID 7
#define GRANT_ID 9
static uint8_t g_buffer[8192];
static int32_t g_cap;
static int g_acquired, g_released;

int32_t wasmos_xfer_buffer_size(void) {
    return g_cap;
}
int32_t wasmos_xfer_buffer_acquire(int32_t n) {
    expect(n == g_cap, "the scan acquires one buffer of the transfer size");
    g_acquired++;
    return BUFFER_ID;
}
int32_t wasmos_xfer_buffer_borrow(int32_t e, int32_t b, int32_t f) {
    (void)e;
    (void)f;
    return b == BUFFER_ID ? GRANT_ID : -1;
}
int32_t wasmos_xfer_buffer_release(int32_t b) {
    if (b == BUFFER_ID)
        g_released++;
    return 0;
}
int32_t wasmos_xfer_buffer_read(int32_t b, void* dst, int32_t len, int32_t off) {
    if (b != BUFFER_ID || off < 0 || len < 0 || off + len > g_cap)
        return -1;
    memcpy(dst, g_buffer + off, (size_t)len);
    return 0;
}
int32_t wasmos_xfer_buffer_write(int32_t b, const void* src, int32_t len, int32_t off) {
    if (b != BUFFER_ID || off < 0 || len < 0 || off + len > g_cap)
        return -1;
    memcpy(g_buffer + off, src, (size_t)len);
    return 0;
}

/* ---- the fake transport -------------------------------------------------------- */

#define FS_EP 4
#define SCAN_EP 6
static wasmos_ipc_message_t g_sent[256];
static int g_sent_count, g_answered;
static int32_t g_ticks = 100;
static int g_silent; /* the filesystem answers nothing */

int32_t wasmos_sched_ticks(void) {
    return g_ticks;
}
int32_t wasmos_ipc_send(int32_t dest, int32_t src, int32_t type, int32_t request_id, int32_t a0,
                        int32_t a1, int32_t a2, int32_t a3) {
    expect(g_sent_count < 256, "the send record has room");
    if (g_sent_count >= 256)
        return 0;
    wasmos_ipc_message_t* m = &g_sent[g_sent_count++];
    memset(m, 0, sizeof(*m));
    m->type = type;
    m->source = src;
    m->destination = dest;
    m->request_id = request_id;
    m->arg0 = a0;
    m->arg1 = a1;
    m->arg2 = a2;
    m->arg3 = a3;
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
/* The loop's receive, park and doorbell calls, which the scan never reaches:
 * it delivers every answer through wasmos_sys_event_loop_dispatch. Each
 * reports nothing queued. */
int32_t wasmos_ipc_try_recv_messages(int32_t e, wasmos_ipc_message_t* out, int32_t len) {
    (void)e;
    (void)out;
    (void)len;
    return 0;
}
int32_t wasmos_ipc_select_wait_recv(int32_t s, int32_t e, wasmos_ipc_message_t* out, int32_t len,
                                    int32_t timeout_ms) {
    (void)s;
    (void)e;
    (void)out;
    (void)len;
    (void)timeout_ms;
    return WASMOS_TIMEOUT;
}
int32_t wasmos_ipc_notification_take(int32_t e) {
    (void)e;
    return 0;
}
/* The wasm libc's assert.h, which TinyCBOR includes here, reports through this. */
void wasmos_assert_fail(const char* expr, const char* file, int line) {
    printf("[fail] assertion %s at %s:%d\n", expr, file, line);
    abort();
}

/* ---- the fake filesystem --------------------------------------------------------- */

typedef struct {
    const char* path; /* absolute */
    uint8_t* bytes;
    uint32_t size;
} file_t;

static file_t g_files[16];
static int g_file_count;
static const char* g_dirs[8]; /* directories that exist besides "/" */
static int g_dir_count;
/* Symbolic links: listed with a trailing "/@", followed by STAT. */
typedef struct {
    const char* path;   /* absolute */
    const char* target; /* absolute */
} link_t;
static link_t g_links[8];
static int g_link_count;
static int g_stats;
static char g_cwd[256];
static int g_open_fd = -1, g_open_file;
static uint32_t g_open_pos;
static int g_refuse_left; /* answer the next requests of g_refuse_type g_refuse_code */
static int32_t g_refuse_type;
static int32_t g_refuse_code;
static int g_read_overreport; /* READ answers one byte more than it wrote */
static int g_chdirs_to_root, g_opens, g_reads;

static void fs_reset(int32_t cap) {
    for (int i = 0; i < g_file_count; ++i)
        free(g_files[i].bytes);
    memset(g_files, 0, sizeof(g_files));
    g_file_count = 0;
    g_dir_count = 0;
    g_link_count = 0;
    g_stats = 0;
    strcpy(g_cwd, "/");
    g_open_fd = -1;
    g_refuse_left = 0;
    g_refuse_type = 0;
    g_refuse_code = WASMOS_ERR_FS_CLIENT_INFLIGHT;
    g_read_overreport = 0;
    g_chdirs_to_root = g_opens = g_reads = 0;
    g_cap = cap;
    g_acquired = g_released = 0;
    g_sent_count = g_answered = 0;
    g_silent = 0;
}

static void add_file(const char* path, const uint8_t* bytes, uint32_t size) {
    file_t* f = &g_files[g_file_count++];
    f->path = path;
    f->bytes = (uint8_t*)malloc(size ? size : 1);
    memcpy(f->bytes, bytes, size);
    f->size = size;
}

static int dir_exists(const char* path) {
    if (strcmp(path, "/") == 0)
        return 1;
    for (int i = 0; i < g_dir_count; ++i)
        if (strcmp(g_dirs[i], path) == 0)
            return 1;
    return 0;
}

/* The names in g_cwd, in file order: its files, then its subdirectories ("/"). */
static int listing(char lines[][64], int max) {
    int n = 0;
    const size_t cl = strlen(g_cwd);
    for (int i = 0; i < g_file_count && n < max; ++i) {
        const char* p = g_files[i].path;
        if (strncmp(p, g_cwd, cl) == 0 && p[cl] == '/' && !strchr(p + cl + 1, '/'))
            snprintf(lines[n++], 64, "%s\n", p + cl + 1);
    }
    for (int i = 0; i < g_dir_count && n < max; ++i) {
        const char* p = g_dirs[i];
        if (strncmp(p, g_cwd, cl) == 0 && p[cl] == '/' && !strchr(p + cl + 1, '/'))
            snprintf(lines[n++], 64, "%s/\n", p + cl + 1);
    }
    for (int i = 0; i < g_link_count && n < max; ++i) {
        const char* p = g_links[i].path;
        if (strncmp(p, g_cwd, cl) == 0 && p[cl] == '/' && !strchr(p + cl + 1, '/'))
            snprintf(lines[n++], 64, "%s/@\n", p + cl + 1);
    }
    return n;
}

static wasmos_ipc_message_t reply(const wasmos_ipc_message_t* req, int32_t type, int32_t a0,
                                  int32_t a1, int32_t a2, int32_t a3) {
    wasmos_ipc_message_t r;
    memset(&r, 0, sizeof(r));
    r.type = type;
    r.source = FS_EP;
    r.request_id = req->request_id;
    r.arg0 = a0;
    r.arg1 = a1;
    r.arg2 = a2;
    r.arg3 = a3;
    return r;
}

/* The filesystem's answer to `req`. */
static wasmos_ipc_message_t answer(const wasmos_ipc_message_t* req) {
    char path[256];
    if (g_refuse_left > 0 && req->type == g_refuse_type) {
        g_refuse_left--;
        return reply(req, FS_IPC_ERROR, g_refuse_code, 0, 0, 0);
    }
    switch (req->type) {
    case FS_IPC_CHDIR_REQ:
        memcpy(path, g_buffer, (size_t)req->arg0);
        path[req->arg0] = '\0';
        if (req->arg0 == 0) {
            g_chdirs_to_root++;
            strcpy(path, "/");
        }
        if (!dir_exists(path))
            return reply(req, FS_IPC_ERROR, WASMOS_ERR_FS_NOT_FOUND, 0, 0, 0);
        strcpy(g_cwd, path);
        return reply(req, FS_IPC_RESP, 0, (int32_t)strlen(path), 0, 0);
    case FS_IPC_READDIR_REQ: {
        char lines[32][64];
        const int n = listing(lines, 32);
        int32_t at = 0, entries = 0, i = req->arg0;
        for (; i < n; ++i) {
            const int32_t len = (int32_t)strlen(lines[i]);
            if (at + len > req->arg1)
                break;
            memcpy(g_buffer + at, lines[i], (size_t)len);
            at += len;
            entries++;
        }
        return reply(req, FS_IPC_RESP, 0, at, entries, i < n ? i : 0);
    }
    case FS_IPC_OPEN_REQ:
        g_opens++;
        memcpy(path, g_buffer, (size_t)req->arg0);
        path[req->arg0] = '\0';
        for (int i = 0; i < g_file_count; ++i)
            if (strcmp(g_files[i].path, path) == 0) {
                expect(g_open_fd < 0, "one package is open at a time");
                g_open_fd = 3;
                g_open_file = i;
                g_open_pos = 0;
                return reply(req, FS_IPC_RESP, g_open_fd, 0, 0, 0);
            }
        return reply(req, FS_IPC_ERROR, WASMOS_ERR_FS_NOT_FOUND, 0, 0, 0);
    case FS_IPC_READ_REQ: {
        g_reads++;
        expect(req->arg0 == g_open_fd, "a read names the open package");
        const file_t* f = &g_files[g_open_file];
        uint32_t n = f->size - g_open_pos;
        if (n > (uint32_t)req->arg1)
            n = (uint32_t)req->arg1;
        memcpy(g_buffer, f->bytes + g_open_pos, n);
        g_open_pos += n;
        return reply(req, FS_IPC_RESP, (int32_t)n + g_read_overreport, 0, 0, 0);
    }
    case FS_IPC_STAT_REQ: {
        /* Follows a link (the scan never asks FS_PATH_NOFOLLOW). */
        g_stats++;
        expect(req->arg1 == 0, "a STAT follows the link");
        memcpy(path, g_buffer, (size_t)req->arg0);
        path[req->arg0] = '\0';
        for (int i = 0; i < g_link_count; ++i)
            if (strcmp(g_links[i].path, path) == 0)
                strcpy(path, g_links[i].target);
        if (dir_exists(path))
            return reply(req, FS_IPC_RESP, 0, 0x4000 | 0755, 0, 0);
        for (int i = 0; i < g_file_count; ++i)
            if (strcmp(g_files[i].path, path) == 0)
                return reply(req, FS_IPC_RESP, (int32_t)g_files[i].size, 0x8000 | 0644, 0, 0);
        return reply(req, FS_IPC_ERROR, WASMOS_ERR_FS_NOT_FOUND, 0, 0, 0);
    }
    case FS_IPC_CLOSE_REQ:
        expect(req->arg0 == g_open_fd, "a close names the open package");
        g_open_fd = -1;
        return reply(req, FS_IPC_RESP, 0, 0, 0, 0);
    default:
        return reply(req, FS_IPC_ERROR, WASMOS_ERR_FS_BAD_ARGS, 0, 0, 0);
    }
}

/* ---- the scan under test ---------------------------------------------------------- */

static wasmos_sys_event_loop_t g_loop;
static app_scan_t* g_scan;
static int g_done;
static int32_t g_status;
static app_catalog_t g_result;
static desktop_listing_t g_desktop;
static uint32_t g_what;

static void on_done(void* user, app_scan_result_t* result, int32_t status) {
    (void)user;
    g_done++;
    g_status = status;
    g_result = result->catalog;
    g_desktop = result->desktop;
    g_what = result->what;
}

/* Answer every send the scan makes, ticking the clock while it waits, until it
 * reports or `max_ticks` pass. */
static void pump(int max_ticks) {
    for (int t = 0; !g_done && t < max_ticks;) {
        if (g_answered < g_sent_count && !g_silent) {
            const wasmos_ipc_message_t req = g_sent[g_answered++];
            const wasmos_ipc_message_t r = answer(&req);
            wasmos_sys_event_loop_dispatch(&g_loop, &r);
            continue;
        }
        g_ticks++;
        t++;
        app_scan_tick(g_scan, g_ticks, 500);
    }
}

static void start_scan(uint32_t what, const char* path, const char* desktop) {
    memset(&g_result, 0, sizeof(g_result));
    memset(&g_desktop, 0, sizeof(g_desktop));
    g_done = 0;
    g_status = 1;
    g_what = 0;
    wasmos_sys_event_loop_init(&g_loop, SCAN_EP, 0x100);
    g_scan = app_scan_create();
    expect(app_scan_start(g_scan, &g_loop, SCAN_EP, FS_EP, what, path, desktop, on_done, NULL) ==
               WASMOS_ERR_NONE,
           "the scan starts");
}

static void start(const char* path) {
    start_scan(APP_SCAN_APPS, path, NULL);
}

static void finish_case(void) {
    expect(g_released == g_acquired && g_acquired == 1, "its transfer buffer is released");
    expect(!app_scan_busy(g_scan), "the scan is idle again");
    app_catalog_clear(&g_result);
    desktop_listing_clear(&g_desktop);
    free(g_scan);
}

/* ---- packages ------------------------------------------------------------------------ */

/* A package: the header, `gap` bytes of header sections, and an asset table
 * holding a manifest with one launcher (none when `display_name` is NULL). */
static uint32_t package(uint8_t* out, uint32_t cap, const char* display_name, const char* category,
                        uint32_t gap, uint32_t offset_override) {
    uint8_t m[256];
    CborEncoder enc, map, arr, l, args;
    wasmos_app_header_t hdr;
    memset(out, 0, cap);
    memset(&hdr, 0, sizeof(hdr));
    memcpy(hdr.magic, WASMOS_APP_MAGIC, WASMOS_APP_MAGIC_LEN);
    hdr.version = WASMOS_APP_VERSION;
    hdr.header_size = sizeof(hdr);
    uint32_t size = (uint32_t)sizeof(hdr) + gap;
    if (display_name) {
        cbor_encoder_init(&enc, m, sizeof(m), 0);
        cbor_encoder_create_map(&enc, &map, 3);
        cbor_encode_text_stringz(&map, "category");
        cbor_encode_text_stringz(&map, category);
        cbor_encode_text_stringz(&map, "launchers");
        cbor_encoder_create_array(&map, &arr, 1);
        cbor_encoder_create_map(&arr, &l, 1);
        cbor_encode_text_stringz(&l, "args");
        cbor_encoder_create_array(&l, &args, 0);
        cbor_encoder_close_container(&l, &args);
        cbor_encoder_close_container(&arr, &l);
        cbor_encoder_close_container(&map, &arr);
        cbor_encode_text_stringz(&map, "display_name");
        cbor_encode_text_stringz(&map, display_name);
        cbor_encoder_close_container(&enc, &map);
        const uint32_t mlen = (uint32_t)cbor_encoder_get_buffer_size(&enc, m);
        const uint16_t fmt = WASMOS_APP_ASSET_FORMAT_CBOR;
        const uint16_t nlen = (uint16_t)strlen(WASMOS_APP_MANIFEST_ASSET);
        hdr.asset_count = 1;
        hdr.asset_offset = offset_override ? offset_override : size;
        hdr.asset_size = 8u + nlen + mlen;
        uint8_t* t = out + size;
        memcpy(t, &fmt, 2);
        memcpy(t + 2, &nlen, 2);
        memcpy(t + 4, &mlen, 4);
        memcpy(t + 8, WASMOS_APP_MANIFEST_ASSET, nlen);
        memcpy(t + 8 + nlen, m, mlen);
        size += hdr.asset_size;
    }
    memcpy(out, &hdr, sizeof(hdr));
    return size + 16; /* and some payload after the table */
}

static void add_package(const char* path, const char* name, const char* category, uint32_t gap) {
    uint8_t bytes[1024];
    add_file(path, bytes, package(bytes, sizeof(bytes), name, category, gap, 0));
}

/* ---- cases -------------------------------------------------------------------------------- */

static void test_lists_the_apps_of_every_directory(void) {
    fs_reset(4096);
    g_dirs[g_dir_count++] = "/apps";
    g_dirs[g_dir_count++] = "/utils";
    g_dirs[g_dir_count++] = "/apps/sub";
    add_package("/apps/zed.wap", "Zed", "Games", 0);
    add_package("/apps/plain.wap", NULL, NULL, 0); /* no manifest */
    add_file("/apps/notes.txt", (const uint8_t*)"x", 1);
    add_package("/utils/calc.wap", "Calc", "Utilities", 0);
    start("/apps:/missing:relative:/utils/");
    pump(100);
    expect(g_done == 1 && g_status == WASMOS_ERR_NONE, "the scan succeeds");
    expect(g_result.count == 2, "both apps with launchers are listed, nothing else");
    expect(g_result.count == 2 && strcmp(g_result.items[0].name, "Zed") == 0 &&
               strcmp(g_result.items[0].path, "/apps/zed.wap") == 0 &&
               strcmp(g_result.items[1].name, "Calc") == 0 &&
               strcmp(g_result.items[1].path, "/utils/calc.wap") == 0,
           "sorted by category, each with its package's path");
    expect(g_opens == 3, "only the *.wap entries are opened");
    expect(strcmp(g_cwd, "/") == 0 && g_chdirs_to_root == 1,
           "the working directory is the root again");
    expect(app_scan_steps(g_scan) == (uint32_t)g_answered, "every answer counts as a step");
    finish_case();
}

static void test_chunks_listings_and_package_prefixes(void) {
    fs_reset(48); /* a few names per READDIR; a header takes several READs */
    g_dirs[g_dir_count++] = "/apps";
    add_package("/apps/a-long-package-name.wap", "Alpha", "Games", 0);
    add_package("/apps/another-long-name.wap", "Beta", "Games", 300);
    add_package("/apps/yet-another-name.wap", "Gamma", "Games", 0);
    start("/apps");
    pump(100);
    expect(g_done == 1 && g_status == WASMOS_ERR_NONE, "the scan succeeds");
    expect(g_result.count == 3, "every package of a listing spread over chunks is listed");
    expect(g_reads > 3 * 3, "each prefix took several reads of at most the buffer size");
    finish_case();
}

static void test_a_table_beyond_any_package_is_not_read(void) {
    fs_reset(4096);
    g_dirs[g_dir_count++] = "/apps";
    uint8_t bytes[1024];
    const uint32_t n = package(bytes, sizeof(bytes), "Far", "Games", 0, 64u << 20);
    add_file("/apps/far.wap", bytes, n);
    add_package("/apps/near.wap", "Near", "Games", 0);
    start("/apps");
    pump(100);
    expect(g_done == 1 && g_status == WASMOS_ERR_NONE, "the scan still succeeds");
    expect(g_result.count == 1 && strcmp(g_result.items[0].name, "Near") == 0,
           "the package whose table lies 64 MiB out is skipped, the next one listed");
    expect(g_reads == 3, "after one read of each header and one of the near table");
    finish_case();
}

static void test_a_read_answering_more_than_asked_skips_the_package(void) {
    fs_reset(4096);
    g_dirs[g_dir_count++] = "/apps";
    add_package("/apps/one.wap", "One", "Games", 0);
    g_read_overreport = 1;
    start("/apps");
    pump(100);
    expect(g_done == 1 && g_status == WASMOS_ERR_NONE && g_result.count == 0,
           "an oversized read answer is not copied: the package is skipped");
    expect(g_open_fd < 0, "and closed");
    finish_case();
}

static void test_an_inflight_refusal_is_asked_again_after_a_pause(void) {
    fs_reset(4096);
    g_dirs[g_dir_count++] = "/apps";
    add_package("/apps/one.wap", "One", "Games", 0);
    g_refuse_type = FS_IPC_OPEN_REQ;
    g_refuse_left = 3;
    start("/apps");
    /* Answer up to the first refused OPEN, then check nothing is resent at once. */
    while (g_answered < g_sent_count && g_refuse_left == 3) {
        const wasmos_ipc_message_t req = g_sent[g_answered++];
        const wasmos_ipc_message_t r = answer(&req);
        wasmos_sys_event_loop_dispatch(&g_loop, &r);
    }
    expect(g_refuse_left == 2 && g_answered == g_sent_count,
           "a CLIENT_INFLIGHT answer is not followed by an immediate resend");
    pump(200);
    expect(g_done == 1 && g_status == WASMOS_ERR_NONE && g_result.count == 1,
           "after three CLIENT_INFLIGHT answers the open goes through and the app is listed");
    finish_case();
}

static void test_an_inflight_refusal_that_persists_fails_the_scan_at_the_root(void) {
    fs_reset(4096);
    g_dirs[g_dir_count++] = "/apps";
    add_package("/apps/one.wap", "One", "Games", 0);
    g_refuse_type = FS_IPC_OPEN_REQ;
    g_refuse_left = 1000;
    start("/apps");
    pump(1000);
    expect(g_done == 1 && g_status == WASMOS_ERR_FS_CLIENT_INFLIGHT,
           "the scan fails as FS_CLIENT_INFLIGHT");
    expect(g_opens == 0 && g_sent_count < 40, "after a bounded number of attempts");
    expect(strcmp(g_cwd, "/") == 0 && g_chdirs_to_root == 1,
           "and moves the working directory back to the root first");
    expect(g_result.count == 0, "reporting no catalog");
    finish_case();
}

/* WASMOS_ERR_FS_BUSY is final (docs/architecture/33-completion-ports.md,
 * "Backends and `FS_BUSY`"): the package whose OPEN it answers is skipped as
 * unreadable, and its OPEN is not sent again. */
static void test_a_busy_open_is_final(void) {
    int open_sends = 0;
    fs_reset(4096);
    g_dirs[g_dir_count++] = "/apps";
    add_package("/apps/one.wap", "One", "Games", 0);
    add_package("/apps/two.wap", "Two", "Games", 0);
    g_refuse_type = FS_IPC_OPEN_REQ;
    g_refuse_code = WASMOS_ERR_FS_BUSY;
    g_refuse_left = 1;
    start("/apps");
    pump(200);
    for (int i = 0; i < g_sent_count; ++i) {
        if (g_sent[i].type == FS_IPC_OPEN_REQ)
            open_sends++;
    }
    expect(g_done == 1 && g_status == WASMOS_ERR_NONE, "the scan completes");
    expect(open_sends == 2 && g_opens == 1, "the refused OPEN is not sent again");
    expect(g_result.count == 1, "and only the other package is listed");
    finish_case();
}

static void test_a_silent_filesystem_ends_the_scan(void) {
    fs_reset(4096);
    g_dirs[g_dir_count++] = "/apps";
    start("/apps");
    g_silent = 1;
    pump(400);
    expect(g_done == 0, "a scan waits while its request is within the stall limit");
    pump(400);
    expect(g_done == 1 && g_status == WASMOS_TIMEOUT, "past it the scan ends as TIMEOUT");
    finish_case();
}

/* The desktop entry named `name`, or NULL. */
static const desktop_entry_t* desktop_find(const char* name) {
    for (uint32_t i = 0; i < g_desktop.count; ++i)
        if (strcmp(g_desktop.items[i].name, name) == 0)
            return &g_desktop.items[i];
    return NULL;
}

static void test_lists_the_desktop_after_the_apps(void) {
    fs_reset(64); /* the listing spans several READDIR chunks */
    g_dirs[g_dir_count++] = "/apps";
    g_dirs[g_dir_count++] = "/user";
    g_dirs[g_dir_count++] = "/user/desktop";
    g_dirs[g_dir_count++] = "/user/desktop/Projects";
    add_package("/apps/calc.wap", "Calc", "Utilities", 0);
    add_file("/user/desktop/notes.txt", (const uint8_t*)"x", 1);
    add_file("/user/desktop/.hidden", (const uint8_t*)"x", 1);
    add_package("/user/desktop/game.wap", "Game", "Games", 0);
    add_package("/user/desktop/plain.wap", NULL, NULL, 0); /* no manifest */
    start_scan(APP_SCAN_APPS | APP_SCAN_DESKTOP, "/apps", "/user/desktop");
    pump(200);
    expect(g_done == 1 && g_status == WASMOS_ERR_NONE, "the scan succeeds");
    expect(g_what == (APP_SCAN_APPS | APP_SCAN_DESKTOP), "it reports what it was asked for");
    expect(g_result.count == 1 && strcmp(g_result.items[0].name, "Calc") == 0,
           "the search path's catalog holds only the search path's apps");
    expect(g_desktop.found == 1, "the desktop directory is there");
    expect(g_desktop.count == 4, "every entry but the hidden one is listed");
    const desktop_entry_t* projects = desktop_find("Projects");
    const desktop_entry_t* notes = desktop_find("notes.txt");
    expect(projects && projects->is_dir, "a directory is listed without its '/', marked");
    expect(notes && !notes->is_dir, "a file is listed unmarked");
    expect(desktop_find("game.wap") && desktop_find("plain.wap"),
           "a package is listed whether or not it has launchers");
    expect(!desktop_find(".hidden"), "a name starting with '.' is not");
    expect(g_desktop.packages.count == 1 && strcmp(g_desktop.packages.items[0].name, "Game") == 0 &&
               strcmp(g_desktop.packages.items[0].path, "/user/desktop/game.wap") == 0,
           "the desktop's packages are read into their own catalog, with their paths");
    expect(strcmp(g_cwd, "/") == 0 && g_chdirs_to_root == 1,
           "the working directory is the root again");
    finish_case();
}

/* Regression: #629 */
static void test_a_desktop_link_shows_as_what_it_leads_to(void) {
    fs_reset(4096);
    g_dirs[g_dir_count++] = "/user/desktop";
    g_dirs[g_dir_count++] = "/user/work";
    add_file("/user/notes.txt", (const uint8_t*)"hello", 5);
    g_links[g_link_count++] = (link_t){"/user/desktop/work", "/user/work"};
    g_links[g_link_count++] = (link_t){"/user/desktop/notes", "/user/notes.txt"};
    g_links[g_link_count++] = (link_t){"/user/desktop/gone", "/user/nowhere"};
    start_scan(APP_SCAN_DESKTOP, "", "/user/desktop");
    pump(200);
    expect(g_done == 1 && g_status == WASMOS_ERR_NONE, "the scan completes");
    expect(g_desktop.count == 3, "every link is listed");
    const desktop_entry_t* work = desktop_find("work");
    const desktop_entry_t* notes = desktop_find("notes");
    const desktop_entry_t* gone = desktop_find("gone");
    expect(work && work->is_link && work->is_dir, "a link to a directory is a directory");
    expect(notes && notes->is_link && !notes->is_dir, "a link to a file is a file");
    expect(gone && gone->is_link && !gone->is_dir, "a link that leads nowhere is a file");
    expect(g_stats == 3, "each link is asked about once");
    expect(g_chdirs_to_root == 1 && strcmp(g_cwd, "/") == 0 && g_released == 1,
           "the root is the working directory again and the buffer released");
    finish_case();
}

static void test_a_missing_desktop_is_an_empty_listing(void) {
    fs_reset(4096);
    g_dirs[g_dir_count++] = "/apps";
    add_package("/apps/calc.wap", "Calc", "Utilities", 0);
    start_scan(APP_SCAN_APPS | APP_SCAN_DESKTOP, "/apps", "/user/desktop");
    pump(100);
    expect(g_done == 1 && g_status == WASMOS_ERR_NONE, "the scan succeeds");
    expect(g_result.count == 1, "with the search path's apps");
    expect(g_desktop.found == 0 && g_desktop.count == 0, "and an empty desktop, not found");
    expect(strcmp(g_cwd, "/") == 0, "the working directory is the root again");
    finish_case();
}

static void test_a_desktop_scan_leaves_the_search_path_alone(void) {
    fs_reset(4096);
    g_dirs[g_dir_count++] = "/apps";
    g_dirs[g_dir_count++] = "/desk";
    add_package("/apps/calc.wap", "Calc", "Utilities", 0);
    add_file("/desk/a.txt", (const uint8_t*)"x", 1);
    start_scan(APP_SCAN_DESKTOP, NULL, "/desk");
    pump(100);
    expect(g_done == 1 && g_status == WASMOS_ERR_NONE, "the scan succeeds");
    expect(g_what == APP_SCAN_DESKTOP && g_result.count == 0, "no catalog is built");
    expect(g_opens == 0, "no package of the search path is opened");
    expect(g_desktop.found == 1 && g_desktop.count == 1, "the desktop is listed");
    expect(strcmp(g_cwd, "/") == 0, "the working directory is the root again");
    finish_case();
}

/* The lookup of test_a_package_the_lookup_knows_is_not_opened: the catalog it
 * stands for knows /apps/zed.wap (as "Known", from its own prefix),
 * /apps/plain.wap (no assets) and /apps/gone.wap (not on disk). */
static uint8_t g_known_prefix[1024];
static uint32_t g_known_len;
static int g_lookups;

static int lookup(void* user, const char* path, const uint8_t** prefix, uint32_t* prefix_len) {
    expect(user == &g_known_len, "the lookup gets its own context");
    g_lookups++;
    if (strcmp(path, "/apps/zed.wap") == 0) {
        *prefix = g_known_prefix;
        *prefix_len = g_known_len;
        return 1;
    }
    if (strcmp(path, "/apps/plain.wap") == 0 || strcmp(path, "/apps/gone.wap") == 0) {
        *prefix = NULL;
        *prefix_len = 0;
        return 1;
    }
    return 0;
}

static void test_a_package_the_lookup_knows_is_not_opened(void) {
    fs_reset(4096);
    g_dirs[g_dir_count++] = "/apps";
    g_dirs[g_dir_count++] = "/desk";
    add_package("/apps/zed.wap", "Zed", "Games", 0);
    add_package("/apps/plain.wap", NULL, NULL, 0);
    add_package("/apps/calc.wap", "Calc", "Utilities", 0);
    add_package("/desk/zed.wap", "Desk", "Games", 0);
    /* The known prefix: its asset table and nothing after it. */
    const uint32_t size = package(g_known_prefix, sizeof(g_known_prefix), "Known", "Games", 8, 0);
    g_known_len = size - 16u;
    g_lookups = 0;
    memset(&g_result, 0, sizeof(g_result));
    memset(&g_desktop, 0, sizeof(g_desktop));
    g_done = 0;
    wasmos_sys_event_loop_init(&g_loop, SCAN_EP, 0x100);
    g_scan = app_scan_create();
    expect(app_scan_set_lookup(g_scan, lookup, &g_known_len) == WASMOS_ERR_NONE,
           "an idle scan takes a lookup");
    expect(app_scan_start(g_scan,
                          &g_loop,
                          SCAN_EP,
                          FS_EP,
                          APP_SCAN_APPS | APP_SCAN_DESKTOP,
                          "/apps",
                          "/desk",
                          on_done,
                          NULL) == WASMOS_ERR_NONE,
           "the scan starts");
    expect(app_scan_set_lookup(g_scan, NULL, NULL) == WASMOS_AGAIN,
           "a scan in flight keeps its lookup");
    pump(100);
    expect(g_done == 1 && g_status == WASMOS_ERR_NONE, "the scan succeeds");
    expect(g_lookups == 3, "the lookup is asked about each package of the search path only");
    expect(g_opens == 2, "only the package it does not know and the desktop's are opened");
    expect(g_result.count == 2 && strcmp(g_result.items[0].name, "Known") == 0 &&
               strcmp(g_result.items[0].path, "/apps/zed.wap") == 0 &&
               g_result.items[0].caps_known == 1 && strcmp(g_result.items[1].name, "Calc") == 0,
           "a known package is listed from the lookup's prefix, the other from disk");
    expect(g_desktop.packages.count == 1 && strcmp(g_desktop.packages.items[0].name, "Desk") == 0,
           "the desktop's packages are read");
    finish_case();
}

/* Answer the scan's sends until the next one to answer is a `type` request,
 * which is left in flight; 0 when the scan ended first. */
static int pump_to(int32_t type) {
    while (!g_done && g_answered < g_sent_count) {
        if (g_sent[g_answered].type == type)
            return 1;
        const wasmos_ipc_message_t req = g_sent[g_answered++];
        const wasmos_ipc_message_t r = answer(&req);
        wasmos_sys_event_loop_dispatch(&g_loop, &r);
    }
    return 0;
}

/* Regression: #1192 -- the app registry's listing makes the workbench's
 * fallback scan of the search path redundant, and a launch waits for a scan in
 * flight to end. Dropped with a `type` request in flight, the scan asks about
 * nothing more of the search path: a package that request opens is closed, the
 * desktop directory is still listed, and the scan ends at the root with no
 * catalog. */
static void dropped_with_in_flight(int32_t type, int opens_before) {
    fs_reset(4096);
    g_dirs[g_dir_count++] = "/apps";
    g_dirs[g_dir_count++] = "/utils";
    g_dirs[g_dir_count++] = "/desk";
    add_package("/apps/one.wap", "One", "Games", 0);
    add_package("/apps/two.wap", "Two", "Games", 0);
    add_package("/apps/three.wap", "Three", "Games", 0);
    add_package("/utils/calc.wap", "Calc", "Utilities", 0);
    add_package("/desk/game.wap", "Game", "Games", 0);
    start_scan(APP_SCAN_APPS | APP_SCAN_DESKTOP, "/apps:/utils", "/desk");
    expect(pump_to(type), "the scan reaches the request it is dropped at");
    expect(g_opens == opens_before, "no package was opened before it");
    app_scan_drop_apps(g_scan);
    expect(app_scan_busy(g_scan), "a dropped scan still ends its request in flight");
    pump(100);
    expect(g_done == 1 && g_status == WASMOS_ERR_NONE, "the scan ends without an error");
    expect(g_what == APP_SCAN_DESKTOP, "its result holds the desktop part only");
    expect(g_result.count == 0, "and no catalog of the search path");
    expect(g_opens == opens_before + (type == FS_IPC_OPEN_REQ ? 1 : 0) + 1,
           "no package of the search path is opened after the drop; the desktop's is");
    expect(g_open_fd < 0, "the package the request in flight opened is closed");
    expect(g_desktop.found == 1 && g_desktop.packages.count == 1 &&
               strcmp(g_desktop.packages.items[0].name, "Game") == 0,
           "the desktop directory is listed and its package read");
    expect(strcmp(g_cwd, "/") == 0 && g_chdirs_to_root == 1,
           "the working directory is the root again");
    finish_case();
}

static void test_dropped_during_an_open(void) {
    dropped_with_in_flight(FS_IPC_OPEN_REQ, 0);
}

static void test_dropped_during_a_read(void) {
    dropped_with_in_flight(FS_IPC_READ_REQ, 1);
}

static void test_dropped_during_a_listing(void) {
    dropped_with_in_flight(FS_IPC_READDIR_REQ, 0);
}

static void test_dropped_during_a_chdir(void) {
    dropped_with_in_flight(FS_IPC_CHDIR_REQ, 0);
}

static void test_dropped_during_a_close(void) {
    dropped_with_in_flight(FS_IPC_CLOSE_REQ, 1);
}

/* An OPEN refused WASMOS_ERR_FS_CLIENT_INFLIGHT waits for its pause before it
 * is sent again; a drop in that pause sends it no more. */
static void test_dropped_while_a_refused_open_waits_to_be_asked_again(void) {
    fs_reset(4096);
    g_dirs[g_dir_count++] = "/apps";
    g_dirs[g_dir_count++] = "/desk";
    add_package("/apps/one.wap", "One", "Games", 0);
    add_package("/desk/game.wap", "Game", "Games", 0);
    g_refuse_type = FS_IPC_OPEN_REQ;
    g_refuse_left = 1;
    start_scan(APP_SCAN_APPS | APP_SCAN_DESKTOP, "/apps", "/desk");
    expect(pump_to(FS_IPC_OPEN_REQ), "the scan reaches the package's OPEN");
    const wasmos_ipc_message_t req = g_sent[g_answered++];
    const wasmos_ipc_message_t r = answer(&req);
    wasmos_sys_event_loop_dispatch(&g_loop, &r);
    expect(g_answered == g_sent_count, "the refused OPEN waits for its pause, unsent");
    const int sent_at_drop = g_sent_count;
    app_scan_drop_apps(g_scan);
    pump(100);
    int opens_after = 0;
    for (int i = sent_at_drop; i < g_sent_count; ++i) {
        if (g_sent[i].type == FS_IPC_OPEN_REQ && g_sent[i].arg0 == (int32_t)strlen("/apps/one.wap"))
            opens_after++;
    }
    expect(g_done == 1 && g_status == WASMOS_ERR_NONE, "the scan ends without an error");
    expect(opens_after == 0, "the refused OPEN is not sent again after the drop");
    expect(g_opens == 1 && g_desktop.packages.count == 1, "only the desktop's package is opened");
    expect(strcmp(g_cwd, "/") == 0, "the working directory is the root again");
    finish_case();
}

int main(void) {
    static const wasmos_test_void_case_t cases[] = {
        {"lists the apps of every directory", test_lists_the_apps_of_every_directory},
        {"chunks listings and package prefixes", test_chunks_listings_and_package_prefixes},
        {"a table beyond any package is not read", test_a_table_beyond_any_package_is_not_read},
        {"a read answering more than asked skips the package",
         test_a_read_answering_more_than_asked_skips_the_package},
        {"a CLIENT_INFLIGHT refusal is asked again after a pause",
         test_an_inflight_refusal_is_asked_again_after_a_pause},
        {"a CLIENT_INFLIGHT refusal that persists fails the scan at the root",
         test_an_inflight_refusal_that_persists_fails_the_scan_at_the_root},
        {"a BUSY open is final: the package is skipped, not asked again",
         test_a_busy_open_is_final},
        {"a silent filesystem ends the scan", test_a_silent_filesystem_ends_the_scan},
        {"lists the desktop after the apps", test_lists_the_desktop_after_the_apps},
        {"a desktop link shows as what it leads to", test_a_desktop_link_shows_as_what_it_leads_to},
        {"a missing desktop is an empty listing", test_a_missing_desktop_is_an_empty_listing},
        {"a desktop scan leaves the search path alone",
         test_a_desktop_scan_leaves_the_search_path_alone},
        {"a package the lookup knows is not opened", test_a_package_the_lookup_knows_is_not_opened},
        {"a scan dropped during an open closes the package and lists the desktop",
         test_dropped_during_an_open},
        {"a scan dropped during a read closes the package and lists the desktop",
         test_dropped_during_a_read},
        {"a scan dropped during a listing opens nothing more of the search path",
         test_dropped_during_a_listing},
        {"a scan dropped during a CHDIR of the search path lists only the desktop",
         test_dropped_during_a_chdir},
        {"a scan dropped during a CLOSE lists only the desktop after it",
         test_dropped_during_a_close},
        {"a scan dropped while a refused OPEN waits sends it no more",
         test_dropped_while_a_refused_open_waits_to_be_asked_again},
    };
    const uint64_t seed = wasmos_test_run_all_void(cases, (int)(sizeof(cases) / sizeof(cases[0])));
    printf("test_workbench_scan: %d checks, %d failures\n", g_checks, g_failures);
    if (g_failures) {
        wasmos_test_report_seed(seed);
    }
    return g_failures == 0 ? 0 : 1;
}
