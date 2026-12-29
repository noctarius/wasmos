/* Host unit test for the workbench's app scan (src/services/workbench/app_scan.c).
 *
 * The scan walks a search path through fs-manager without blocking: CHDIR and
 * chunked READDIR per directory, OPEN / READ / CLOSE per package, CHDIR back to
 * the root, each a request of the libsys fs layer's callback form. These cases
 * run it against a fake filesystem behind a fake fs layer that answers each
 * request through its callback, and pin what it lists, how it reads a package
 * in chunks, what it skips, how it treats a final WASMOS_ERR_FS_BUSY and a
 * silent filesystem (its request cancelled, the scan ended TIMEOUT), and that
 * it leaves the root as the working directory and no request in flight however
 * it ends. The desktop cases pin the desktop directory's listing: every
 * visible entry, directories marked, its packages read into a catalog of their
 * own, a missing directory empty, and a symbolic link a directory when the
 * STAT that follows it finds one. The drop cases pin a scan whose search path
 * is no longer wanted: it asks about nothing more of it, closes what it opened
 * and still lists the desktop.
 *
 * The fake layer records every request; pump() answers them in order. Each
 * answer holds at most g_cap bytes, a limit the case chooses, so listings and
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

/* ---- the fake fs layer ------------------------------------------------------------ */

/* The callback form of the libsys fs layer (wasmos/libsys.h, "The libsys fs
 * layer"), as the scan sees it: a send is taken and recorded, its callback
 * runs later, from pump(), never inside the send; a record not idle is refused
 * WASMOS_ERR_FS_BAD_ARGS; a cancel ends the request at once with
 * WASMOS_ERR_CHAN_CANCELLED; a result longer than the request's result_max
 * ends it WASMOS_ERR_CHAN_RESULT_TOO_LARGE. */
typedef struct {
    wasmos_sys_wasm_fs_request_t* req;
    uint32_t opcode;
    uint8_t payload[WASMOS_SYS_FS_CHAN_MAX_REQUEST];
    uint32_t length;
    void* dst;
    uint32_t result_max;
    wasmos_sys_wasm_fs_done_fn done;
    void* user;
    int live; /* not answered or cancelled yet */
} sent_t;

#define FS_EP 4
static sent_t g_sent[256];
static int g_sent_count, g_answered, g_cancels;
static int32_t g_ticks = 100;
static int g_silent;  /* the filesystem answers nothing */
static int32_t g_cap; /* the most bytes one answer holds */

int32_t wasmos_sched_ticks(void) {
    return g_ticks;
}

int32_t wasmos_sys_wasm_fs_request_send_cb(wasmos_sys_event_loop_t* loop,
                                           wasmos_sys_wasm_fs_request_t* request,
                                           int32_t fs_endpoint, uint32_t opcode,
                                           const void* payload, uint32_t length, void* dst,
                                           uint32_t result_max, wasmos_sys_wasm_fs_done_fn done,
                                           void* user) {
    expect(fs_endpoint == FS_EP, "a request goes to fs-manager");
    if (!loop || !request || !done || request->state != WASMOS_SYS_FS_REQUEST_IDLE ||
        length > WASMOS_SYS_FS_CHAN_MAX_REQUEST || (result_max && !dst))
        return WASMOS_ERR_FS_BAD_ARGS;
    expect(g_sent_count < 256, "the send record has room");
    if (g_sent_count >= 256)
        return WASMOS_NOMEM;
    sent_t* m = &g_sent[g_sent_count++];
    memset(m, 0, sizeof(*m));
    m->req = request;
    m->opcode = opcode;
    memcpy(m->payload, payload, length);
    m->length = length;
    m->dst = dst;
    m->result_max = result_max;
    m->done = done;
    m->user = user;
    m->live = 1;
    request->state = WASMOS_SYS_FS_REQUEST_SUBMITTED;
    memset(&request->reply, 0, sizeof(request->reply));
    return WASMOS_ERR_NONE;
}

int32_t wasmos_sys_wasm_fs_path_send_cb(wasmos_sys_event_loop_t* loop,
                                        wasmos_sys_wasm_fs_request_t* request, int32_t fs_endpoint,
                                        uint32_t opcode, const char* path, int32_t flags, void* dst,
                                        uint32_t result_max, wasmos_sys_wasm_fs_done_fn done,
                                        void* user) {
    uint8_t rec[sizeof(wasmos_fs_path_req_t) + 512];
    const size_t len = path ? strlen(path) : 0;
    if (len == 0)
        return WASMOS_ERR_FS_BAD_ARGS;
    if (len > 512)
        return WASMOS_ERR_FS_PATH_TOO_LONG;
    const wasmos_fs_path_req_t p = {.path_len = (uint32_t)len, .flags = (uint32_t)flags};
    memcpy(rec, &p, sizeof(p));
    memcpy(rec + sizeof(p), path, len);
    return wasmos_sys_wasm_fs_request_send_cb(loop,
                                              request,
                                              fs_endpoint,
                                              opcode,
                                              rec,
                                              (uint32_t)(sizeof(p) + len),
                                              dst,
                                              result_max,
                                              done,
                                              user);
}

/* End request `m` with `status`, its reply words and `n` result bytes. */
static void end_request(sent_t* m, int32_t status, int32_t a0, int32_t a1, int32_t a2, int32_t a3,
                        const void* result, uint32_t n) {
    if (status == 0 && n > m->result_max)
        status = WASMOS_ERR_CHAN_RESULT_TOO_LARGE;
    if (status == 0 && n)
        memcpy(m->dst, result, n);
    m->live = 0;
    m->req->state = WASMOS_SYS_FS_REQUEST_IDLE;
    if (status == 0)
        m->req->reply = (wasmos_ipc_message_t){
            .type = FS_IPC_RESP, .arg0 = a0, .arg1 = a1, .arg2 = a2, .arg3 = a3};
    m->done(m->user, m->req, status);
}

void wasmos_sys_wasm_fs_request_cancel(wasmos_sys_wasm_fs_request_t* request) {
    for (int i = 0; i < g_sent_count; ++i)
        if (g_sent[i].live && g_sent[i].req == request) {
            g_cancels++;
            end_request(&g_sent[i], WASMOS_ERR_CHAN_CANCELLED, 0, 0, 0, 0, NULL, 0);
            return;
        }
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
static uint32_t g_refuse_type;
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
    g_refuse_code = WASMOS_ERR_FS_BUSY;
    g_read_overreport = 0;
    g_chdirs_to_root = g_opens = g_reads = 0;
    g_cap = cap;
    g_sent_count = g_answered = g_cancels = 0;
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

/* The path a path request names. */
static void request_path(const sent_t* m, char* out, size_t cap) {
    wasmos_fs_path_req_t p;
    memcpy(&p, m->payload, sizeof(p));
    const size_t n = p.path_len < cap ? p.path_len : cap - 1u;
    memcpy(out, m->payload + sizeof(p), n);
    out[n] = '\0';
}

/* The descriptor an fd request names. */
static int32_t request_fd(const sent_t* m) {
    wasmos_fs_fd_req_t f;
    memcpy(&f, m->payload, sizeof(f));
    return (int32_t)f.fd;
}

/* The filesystem's answer to request `m`, through its callback. */
static void answer(sent_t* m) {
    char path[256];
    if (g_refuse_left > 0 && m->opcode == g_refuse_type) {
        g_refuse_left--;
        end_request(m, g_refuse_code, 0, 0, 0, 0, NULL, 0);
        return;
    }
    switch (m->opcode) {
    case FS_IPC_CHDIR_REQ:
        request_path(m, path, sizeof(path));
        if (strcmp(path, "/") == 0)
            g_chdirs_to_root++;
        if (!dir_exists(path)) {
            end_request(m, WASMOS_ERR_FS_NOT_FOUND, 0, 0, 0, 0, NULL, 0);
            return;
        }
        strcpy(g_cwd, path);
        end_request(m, 0, 0, (int32_t)strlen(path), 0, 0, path, (uint32_t)strlen(path));
        return;
    case FS_IPC_READDIR_REQ: {
        char lines[32][64];
        char out[4096];
        wasmos_fs_readdir_req_t rd;
        memcpy(&rd, m->payload, sizeof(rd));
        expect(rd.path_len == 0, "a READDIR lists the working directory");
        const int n = listing(lines, 32);
        const uint32_t room = m->result_max < (uint32_t)g_cap ? m->result_max : (uint32_t)g_cap;
        uint32_t at = 0;
        int32_t entries = 0, i = (int32_t)rd.cursor;
        for (; i < n; ++i) {
            const uint32_t len = (uint32_t)strlen(lines[i]);
            if (at + len > room || at + len > sizeof(out))
                break;
            memcpy(out + at, lines[i], len);
            at += len;
            entries++;
        }
        end_request(m, 0, 0, (int32_t)at, entries, i < n ? i : 0, out, at);
        return;
    }
    case FS_IPC_OPEN_REQ:
        g_opens++;
        request_path(m, path, sizeof(path));
        for (int i = 0; i < g_file_count; ++i)
            if (strcmp(g_files[i].path, path) == 0) {
                expect(g_open_fd < 0, "one package is open at a time");
                g_open_fd = 3;
                g_open_file = i;
                g_open_pos = 0;
                end_request(m, 0, g_open_fd, 0, 0, 0, NULL, 0);
                return;
            }
        end_request(m, WASMOS_ERR_FS_NOT_FOUND, 0, 0, 0, 0, NULL, 0);
        return;
    case FS_IPC_READ_REQ: {
        g_reads++;
        expect(request_fd(m) == g_open_fd, "a read names the open package");
        const file_t* f = &g_files[g_open_file];
        uint32_t n = f->size - g_open_pos;
        if (n > m->result_max)
            n = m->result_max;
        if (n > (uint32_t)g_cap)
            n = (uint32_t)g_cap;
        const uint32_t from = g_open_pos;
        g_open_pos += n;
        end_request(m, 0, (int32_t)n + g_read_overreport, 0, 0, 0, f->bytes + from, n);
        return;
    }
    case FS_IPC_STAT_REQ: {
        /* Follows a link (the scan never asks FS_PATH_NOFOLLOW). */
        wasmos_fs_path_req_t p;
        memcpy(&p, m->payload, sizeof(p));
        g_stats++;
        expect(p.flags == 0, "a STAT follows the link");
        request_path(m, path, sizeof(path));
        for (int i = 0; i < g_link_count; ++i)
            if (strcmp(g_links[i].path, path) == 0)
                strcpy(path, g_links[i].target);
        if (dir_exists(path)) {
            end_request(m, 0, 0, 0x4000 | 0755, 0, 0, NULL, 0);
            return;
        }
        for (int i = 0; i < g_file_count; ++i)
            if (strcmp(g_files[i].path, path) == 0) {
                end_request(m, 0, (int32_t)g_files[i].size, 0x8000 | 0644, 0, 0, NULL, 0);
                return;
            }
        end_request(m, WASMOS_ERR_FS_NOT_FOUND, 0, 0, 0, 0, NULL, 0);
        return;
    }
    case FS_IPC_CLOSE_REQ:
        expect(request_fd(m) == g_open_fd, "a close names the open package");
        g_open_fd = -1;
        end_request(m, 0, 0, 0, 0, 0, NULL, 0);
        return;
    default:
        end_request(m, WASMOS_ERR_FS_BAD_ARGS, 0, 0, 0, 0, NULL, 0);
        return;
    }
}

/* Answer the next request in order; a cancelled one is passed over. Returns
 * 0 when none is left. */
static int answer_next(void) {
    while (g_answered < g_sent_count) {
        sent_t* m = &g_sent[g_answered++];
        if (m->live) {
            answer(m);
            return 1;
        }
    }
    return 0;
}

/* ---- the scan under test ---------------------------------------------------------- */

/* The loop the scan runs on: the fake layer only needs its address. */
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
        if (!g_silent && answer_next())
            continue;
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
    g_scan = app_scan_create();
    expect(app_scan_start(g_scan, &g_loop, FS_EP, what, path, desktop, on_done, NULL) ==
               WASMOS_ERR_NONE,
           "the scan starts");
}

static void start(const char* path) {
    start_scan(APP_SCAN_APPS, path, NULL);
}

/* Answer what the scan left in flight once it ended (a CLOSE it sent and did
 * not wait for), then check nothing is left. */
static void finish_case(void) {
    while (!g_silent && answer_next()) {
    }
    int live = 0;
    for (int i = 0; i < g_sent_count; ++i)
        live += g_sent[i].live;
    expect(live == 0, "no request is left in flight");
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
        if (g_sent[i].opcode == FS_IPC_OPEN_REQ)
            open_sends++;
    }
    expect(g_done == 1 && g_status == WASMOS_ERR_NONE, "the scan completes");
    expect(open_sends == 2 && g_opens == 1, "the refused OPEN is not sent again");
    expect(g_result.count == 1, "and only the other package is listed");
    finish_case();
}

/* A filesystem that stops answering: past the stall limit the request in
 * flight is cancelled and the scan ends TIMEOUT, once. */
static void test_a_silent_filesystem_ends_the_scan(void) {
    fs_reset(4096);
    g_dirs[g_dir_count++] = "/apps";
    start("/apps");
    g_silent = 1;
    pump(400);
    expect(g_done == 0, "a scan waits while its request is within the stall limit");
    pump(400);
    expect(g_done == 1 && g_status == WASMOS_TIMEOUT, "past it the scan ends as TIMEOUT");
    expect(g_cancels == 1, "its request in flight is cancelled");
    pump(400);
    expect(g_done == 1, "and the scan reports once");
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
    expect(g_chdirs_to_root == 1 && strcmp(g_cwd, "/") == 0,
           "the root is the working directory again");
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
    g_scan = app_scan_create();
    expect(app_scan_set_lookup(g_scan, lookup, &g_known_len) == WASMOS_ERR_NONE,
           "an idle scan takes a lookup");
    expect(app_scan_start(g_scan,
                          &g_loop,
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

/* Answer the scan's requests until the next one to answer is a `type`
 * request, which is left in flight; 0 when the scan ended first. */
static int pump_to(uint32_t type) {
    while (!g_done && g_answered < g_sent_count) {
        if (g_sent[g_answered].live && g_sent[g_answered].opcode == type)
            return 1;
        (void)answer_next();
    }
    return 0;
}

/* Regression: #1192 -- the app registry's listing makes the workbench's
 * fallback scan of the search path redundant, and a launch waits for a scan in
 * flight to end. Dropped with a `type` request in flight, the scan asks about
 * nothing more of the search path: a package that request opens is closed, the
 * desktop directory is still listed, and the scan ends at the root with no
 * catalog. */
static void dropped_with_in_flight(uint32_t type, int opens_before) {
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

int main(void) {
    static const wasmos_test_void_case_t cases[] = {
        {"lists the apps of every directory", test_lists_the_apps_of_every_directory},
        {"chunks listings and package prefixes", test_chunks_listings_and_package_prefixes},
        {"a table beyond any package is not read", test_a_table_beyond_any_package_is_not_read},
        {"a read answering more than asked skips the package",
         test_a_read_answering_more_than_asked_skips_the_package},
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
    };
    const uint64_t seed = wasmos_test_run_all_void(cases, (int)(sizeof(cases) / sizeof(cases[0])));
    printf("test_workbench_scan: %d checks, %d failures\n", g_checks, g_failures);
    if (g_failures) {
        wasmos_test_report_seed(seed);
    }
    return g_failures == 0 ? 0 : 1;
}
