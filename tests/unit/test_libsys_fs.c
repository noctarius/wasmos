/* test_libsys_fs.c - the libsys fs layer (src/libsys/wasm/fs_wasm.c; contract
 * in wasmos/libsys.h, "The libsys fs layer") against a stub fs-manager over
 * the simulated kernel of chan_sim.c (stub: fs_chan_host.c).
 *
 * The requests run on event loops of the test's own, each over its own
 * receiver endpoint, and settle only through polls of their loop. Each case
 * runs in a child process, because the layer keeps a loop's fs channel for as
 * long as the process lives.
 *
 * Regression: #655 -- an fs request's future rejected every refusal with -1,
 * dropping the packed code fs-manager answered with. A request rejects with
 * the code its completion carries, and WASMOS_ERR_FS_BUSY is final: one
 * submission, no yield.
 *
 * Regression: #817 -- a request to an fs-manager that had ended was reported
 * as WASMOS_ERR_FS_BACKEND_IPC rather than WASMOS_PEER_GONE, and after
 * fs-manager restarted at a new endpoint requests went to the dead one. A
 * request to an ended fs-manager, and one outstanding when it ends, rejects
 * with WASMOS_PEER_GONE; a request naming fs-manager's new endpoint opens a
 * channel to it. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>

#include "fcntl.h"
#include "fs_chan_host.h"
#include "wasmos_driver_abi.h"

/* The host's, which WASMOS libc's <unistd.h> does not declare. */
int fork(void);
void _exit(int status) __attribute__((noreturn));

static int g_failures;
static int g_checks;

/* The layer's channels live as long as the process and have no teardown. */
const char* __asan_default_options(void);  // NOLINT(bugprone-reserved-identifier): ASan's hook
const char* __asan_default_options(void) { // NOLINT(bugprone-reserved-identifier)
    return "detect_leaks=0";
}

#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        g_checks++;                                                                                \
        if (!(cond)) {                                                                             \
            g_failures++;                                                                          \
            printf("  [FAIL] %s (%s:%d)\n", (msg), __FILE__, __LINE__);                            \
        }                                                                                          \
    } while (0)

/* A loop over a fresh receiver endpoint of the process. */
static void loop_new(wasmos_sys_event_loop_t* loop) {
    wasmos_sys_event_loop_init(loop, wasmos_ipc_create_endpoint(), 100);
}

/* Poll `loop` until `f` settles, at most 64 polls; returns whether it did. */
static int settle(wasmos_sys_event_loop_t* loop, wasmos_future_t* f) {
    int32_t status = 0;
    uintptr_t value = 0;
    for (int i = 0; i < 64 && f; ++i) {
        if (wasmos_future_poll(f, &status, &value)) {
            return 1;
        }
        (void)wasmos_sys_event_loop_poll(loop, 1);
    }
    return f && wasmos_future_poll(f, &status, &value);
}

static int32_t ep(void) {
    return (int32_t)fsh_endpoint();
}

/* The id of the process's newest live buffer of `size` bytes; 0 for none. */
static uint32_t newest_buf(uint32_t size) {
    for (int i = g_sim.nbufs - 1; i >= 0; --i) {
        const sbuf_t* b = &g_sim.bufs[i];
        if (b->live && b->owner == HOST_PROC_CTX && b->size == size) {
            return BUF_BASE + (uint32_t)i;
        }
    }
    return 0;
}

/* The live borrow through which the process lent buffer `id`, or NULL. */
static sborrow_t* lent(uint32_t id) {
    for (int i = 0; i < g_sim.nborrows; ++i) {
        sborrow_t* b = &g_sim.borrows[i];
        if (b->live && b->buffer == id && b->lender == HOST_PROC_CTX) {
            return b;
        }
    }
    return NULL;
}

/* Poll `loop` `n` times. */
static void spin(wasmos_sys_event_loop_t* loop, int n) {
    for (int i = 0; i < n; ++i) {
        (void)wasmos_sys_event_loop_poll(loop, 1);
    }
}

/* Open `path` on `loop` and return the fd. */
static int32_t open_on(wasmos_sys_event_loop_t* loop, const char* path, int32_t flags) {
    wasmos_sys_wasm_fs_request_t r;
    wasmos_sys_wasm_fs_request_init(&r);
    wasmos_future_t* f = wasmos_sys_wasm_fs_open_async(loop, &r, ep(), path, flags);
    CHECK(settle(loop, f), "the open settles");
    return wasmos_sys_wasm_fs_request_result(&r, NULL);
}

/* A path request record: a wasmos_fs_path_req_t, then `path`. */
static uint32_t path_record(uint8_t* out, const char* path) {
    const wasmos_fs_path_req_t p = {.path_len = (uint32_t)strlen(path), .flags = 0};
    memcpy(out, &p, sizeof(p));
    memcpy(out + sizeof(p), path, p.path_len);
    return (uint32_t)sizeof(p) + p.path_len;
}

/* A request resolves with its completion's reply words, and the result is
 * the reply's arg0; before it settles the result is WASMOS_AGAIN, and a
 * record in flight takes no second request. */
static void test_a_request_resolves_with_its_reply(void) {
    wasmos_sys_event_loop_t loop;
    wasmos_sys_wasm_fs_request_t r;
    wasmos_sys_wasm_fs_request_t s;
    fsh_reset();
    fsh_file_set("/file", "abcd", 4);
    loop_new(&loop);
    wasmos_sys_wasm_fs_request_init(&r);
    wasmos_sys_wasm_fs_request_init(&s);
    wasmos_future_t* f = wasmos_sys_wasm_fs_stat_async(&loop, &r, ep(), "/file", 0);
    CHECK(f != NULL, "the stat starts");
    CHECK(wasmos_sys_wasm_fs_request_result(&r, NULL) == WASMOS_AGAIN, "unsettled is AGAIN");
    CHECK(wasmos_sys_wasm_fs_stat_async(&loop, &r, ep(), "/file", 0) == NULL,
          "a record in flight takes no second request");
    CHECK(settle(&loop, f), "the stat settles");
    wasmos_ipc_message_t reply;
    CHECK(wasmos_sys_wasm_fs_request_result(&r, &reply) == 4, "the result is the size");
    CHECK((reply.arg1 & 0xF000) == 0x8000, "the reply carries the mode");
    CHECK(wasmos_sys_wasm_fs_request_result(NULL, NULL) == WASMOS_ERR_FS_BAD_ARGS,
          "a NULL record is BAD_ARGS");
}

/* Regression: #655. A refusal rejects with the code its completion carries,
 * and the result reports it; BUSY is final. */
static void test_a_refusal_rejects_with_its_code(void) {
    wasmos_sys_event_loop_t loop;
    wasmos_sys_wasm_fs_request_t r;
    int32_t status = 0;
    uintptr_t value = 0;
    fsh_reset();
    loop_new(&loop);
    wasmos_sys_wasm_fs_request_init(&r);
    wasmos_future_t* f = wasmos_sys_wasm_fs_open_async(&loop, &r, ep(), "/missing", O_RDONLY);
    CHECK(settle(&loop, f), "the open settles");
    CHECK(wasmos_future_poll(f, &status, &value) && status == WASMOS_ERR_FS_NOT_FOUND,
          "it rejects NOT_FOUND");
    CHECK(wasmos_sys_wasm_fs_request_result(&r, NULL) == WASMOS_ERR_FS_NOT_FOUND,
          "and reports NOT_FOUND");
    fsh_fail_next(WASMOS_ERR_FS_BUSY);
    const int requests = g_fsh_requests;
    f = wasmos_sys_wasm_fs_close_async(&loop, &r, ep(), 3);
    CHECK(settle(&loop, f), "the close settles");
    CHECK(wasmos_sys_wasm_fs_request_result(&r, NULL) == WASMOS_ERR_FS_BUSY, "it is BUSY");
    CHECK(g_fsh_requests == requests + 1, "submitted once");
    CHECK(g_fsh_yields == 0, "nothing was yielded for");
}

/* Regression: #817. A request to an fs-manager that has ended, and one
 * outstanding when it ends, rejects with WASMOS_PEER_GONE. */
static void test_an_ended_fs_manager_is_peer_gone(void) {
    wasmos_sys_event_loop_t loop;
    wasmos_sys_wasm_fs_request_t r;
    fsh_reset();
    loop_new(&loop);
    wasmos_sys_wasm_fs_request_init(&r);
    fsh_end_on_request();
    wasmos_future_t* f = wasmos_sys_wasm_fs_close_async(&loop, &r, ep(), 3);
    CHECK(settle(&loop, f), "the outstanding close settles");
    CHECK(wasmos_sys_wasm_fs_request_result(&r, NULL) == WASMOS_PEER_GONE, "it is PEER_GONE");
    f = wasmos_sys_wasm_fs_close_async(&loop, &r, ep(), 3);
    CHECK(settle(&loop, f), "a later close settles");
    CHECK(wasmos_sys_wasm_fs_request_result(&r, NULL) == WASMOS_PEER_GONE, "it is PEER_GONE");
    CHECK(g_fsh_requests == 1, "the later close reached nothing");
}

/* Regression: #817. A request naming fs-manager's new endpoint after a
 * restart opens a channel to it and completes there. */
static void test_a_restarted_fs_manager_gets_a_new_channel(void) {
    wasmos_sys_event_loop_t loop;
    wasmos_sys_wasm_fs_request_t r;
    fsh_reset();
    fsh_file_set("/file", "abcd", 4);
    loop_new(&loop);
    wasmos_sys_wasm_fs_request_init(&r);
    wasmos_future_t* f = wasmos_sys_wasm_fs_stat_async(&loop, &r, ep(), "/file", 0);
    CHECK(settle(&loop, f) && wasmos_sys_wasm_fs_request_result(&r, NULL) == 4,
          "the first stat completes");
    fsh_restart();
    f = wasmos_sys_wasm_fs_stat_async(&loop, &r, ep(), "/file", 0);
    CHECK(settle(&loop, f) && wasmos_sys_wasm_fs_request_result(&r, NULL) == 4,
          "a stat after the restart completes");
    CHECK(g_fsh_opens == 2, "over a second channel");
}

/* Each loop has its own channel, and a request settles only through polls of
 * the loop it was sent on. */
static void test_each_loop_has_its_own_channel(void) {
    wasmos_sys_event_loop_t a;
    wasmos_sys_event_loop_t b;
    wasmos_sys_wasm_fs_request_t ra;
    wasmos_sys_wasm_fs_request_t rb;
    int32_t status = 0;
    uintptr_t value = 0;
    fsh_reset();
    fsh_file_set("/file", "abcd", 4);
    loop_new(&a);
    loop_new(&b);
    wasmos_sys_wasm_fs_request_init(&ra);
    wasmos_sys_wasm_fs_request_init(&rb);
    wasmos_future_t* fa = wasmos_sys_wasm_fs_stat_async(&a, &ra, ep(), "/file", 0);
    wasmos_future_t* fb = wasmos_sys_wasm_fs_stat_async(&b, &rb, ep(), "/file", 0);
    CHECK(settle(&b, fb), "b's stat settles through b");
    CHECK(!wasmos_future_poll(fa, &status, &value), "a's stat waits for a's polls");
    CHECK(settle(&a, fa), "a's stat settles through a");
    CHECK(g_fsh_opens == 2, "two channels");
}

/* Two large reads at once on one loop: the first holds the loop's read
 * buffer, the second takes what a slice of the result buffer holds, and both
 * land in their destinations. */
static void test_a_read_finding_the_buffer_held_goes_short(void) {
    static uint8_t content[64 * 1024];
    static uint8_t got_a[sizeof(content)];
    static uint8_t got_b[sizeof(content)];
    wasmos_sys_event_loop_t loop;
    wasmos_sys_wasm_fs_request_t open_r;
    wasmos_sys_wasm_fs_request_t ra;
    wasmos_sys_wasm_fs_request_t rb;
    for (uint32_t i = 0; i < sizeof(content); ++i) {
        content[i] = (uint8_t)(i * 5u + (i >> 9));
    }
    fsh_reset();
    fsh_file_set("/big", content, sizeof(content));
    loop_new(&loop);
    wasmos_sys_wasm_fs_request_init(&open_r);
    wasmos_sys_wasm_fs_request_init(&ra);
    wasmos_sys_wasm_fs_request_init(&rb);
    wasmos_future_t* f = wasmos_sys_wasm_fs_open_async(&loop, &open_r, ep(), "/big", O_RDONLY);
    CHECK(settle(&loop, f), "the first open settles");
    const int32_t fd_a = wasmos_sys_wasm_fs_request_result(&open_r, NULL);
    f = wasmos_sys_wasm_fs_open_async(&loop, &open_r, ep(), "/big", O_RDONLY);
    CHECK(settle(&loop, f), "the second open settles");
    const int32_t fd_b = wasmos_sys_wasm_fs_request_result(&open_r, NULL);
    CHECK(fd_a >= 3 && fd_b >= 3 && fd_a != fd_b, "two descriptors");
    wasmos_future_t* fa =
        wasmos_sys_wasm_fs_read_async(&loop, &ra, ep(), fd_a, got_a, (int32_t)sizeof(got_a));
    wasmos_future_t* fb =
        wasmos_sys_wasm_fs_read_async(&loop, &rb, ep(), fd_b, got_b, (int32_t)sizeof(got_b));
    CHECK(settle(&loop, fa) && settle(&loop, fb), "both reads settle");
    const int32_t na = wasmos_sys_wasm_fs_request_result(&ra, NULL);
    const int32_t nb = wasmos_sys_wasm_fs_request_result(&rb, NULL);
    CHECK(na == (int32_t)sizeof(content), "the first read takes the whole file");
    CHECK(nb == (int32_t)WASMOS_SYS_FS_SLICE_MAX, "the second goes short");
    CHECK(memcmp(got_a, content, sizeof(content)) == 0, "the first read's bytes");
    CHECK(memcmp(got_b, content, (size_t)nb) == 0, "the second read's bytes");
}

/* A write too large to ride in the request goes from the loop's write buffer
 * and lands in the file. */
static void test_a_large_write_lands(void) {
    static uint8_t content[100 * 1024];
    wasmos_sys_event_loop_t loop;
    wasmos_sys_wasm_fs_request_t r;
    for (uint32_t i = 0; i < sizeof(content); ++i) {
        content[i] = (uint8_t)(i * 3u + (i >> 10));
    }
    fsh_reset();
    loop_new(&loop);
    wasmos_sys_wasm_fs_request_init(&r);
    wasmos_future_t* f =
        wasmos_sys_wasm_fs_open_async(&loop, &r, ep(), "/out", O_WRONLY | O_CREAT | O_TRUNC);
    CHECK(settle(&loop, f), "the open settles");
    const int32_t fd = wasmos_sys_wasm_fs_request_result(&r, NULL);
    f = wasmos_sys_wasm_fs_write_async(&loop, &r, ep(), fd, content, (int32_t)sizeof(content));
    CHECK(settle(&loop, f), "the write settles");
    CHECK(wasmos_sys_wasm_fs_request_result(&r, NULL) == (int32_t)sizeof(content),
          "every byte is written");
    const fsh_file_t* file = fsh_file("/out");
    CHECK(file && file->size == sizeof(content) &&
              memcmp(file->data, content, sizeof(content)) == 0,
          "the file holds them");
}

/* Two large writes at once on one loop: the first goes from the loop's write
 * buffer, the second, finding it held, carries what fits in its request, and
 * both land. */
static void test_two_large_writes_at_once_both_land(void) {
    static uint8_t content[100 * 1024];
    wasmos_sys_event_loop_t loop;
    wasmos_sys_wasm_fs_request_t ra;
    wasmos_sys_wasm_fs_request_t rb;
    for (uint32_t i = 0; i < sizeof(content); ++i) {
        content[i] = (uint8_t)(i * 7u + (i >> 11));
    }
    fsh_reset();
    loop_new(&loop);
    const int32_t fa = open_on(&loop, "/a", O_WRONLY | O_CREAT | O_TRUNC);
    const int32_t fb = open_on(&loop, "/b", O_WRONLY | O_CREAT | O_TRUNC);
    wasmos_sys_wasm_fs_request_init(&ra);
    wasmos_sys_wasm_fs_request_init(&rb);
    wasmos_future_t* wa =
        wasmos_sys_wasm_fs_write_async(&loop, &ra, ep(), fa, content, (int32_t)sizeof(content));
    wasmos_future_t* wb =
        wasmos_sys_wasm_fs_write_async(&loop, &rb, ep(), fb, content, (int32_t)sizeof(content));
    CHECK(settle(&loop, wa) && settle(&loop, wb), "both writes settle");
    const int32_t na = wasmos_sys_wasm_fs_request_result(&ra, NULL);
    const int32_t nb = wasmos_sys_wasm_fs_request_result(&rb, NULL);
    CHECK(na == (int32_t)sizeof(content), "the first writes every byte");
    CHECK(nb == (int32_t)WASMOS_SYS_FS_WRITE_INLINE_MAX, "the second goes short");
    const fsh_file_t* a = fsh_file("/a");
    const fsh_file_t* b = fsh_file("/b");
    CHECK(a && a->size == (uint32_t)na && memcmp(a->data, content, (size_t)na) == 0,
          "the first file holds its bytes");
    CHECK(b && b->size == (uint32_t)nb && memcmp(b->data, content, (size_t)nb) == 0,
          "the second file holds its bytes");
}

/* A READ_PATH, a READLINK and a CHDIR whose results need the read buffer wait
 * while a stream READ holds it, and go in turn once it is free. */
static void test_requests_waiting_for_the_read_buffer_go_in_turn(void) {
    static uint8_t got_text[64 * 1024];
    static uint8_t got_link[8192];
    static uint8_t got_cwd[8192];
    static uint8_t got_tty[64 * 1024];
    uint8_t rec[128];
    wasmos_sys_event_loop_t loop;
    wasmos_sys_wasm_fs_request_t tty;
    wasmos_sys_wasm_fs_request_t text;
    wasmos_sys_wasm_fs_request_t link;
    wasmos_sys_wasm_fs_request_t cwd;
    int32_t status = 0;
    uintptr_t value = 0;
    fsh_reset();
    fsh_file_stream("/tty");
    loop_new(&loop);
    const int32_t fd = open_on(&loop, "/tty", O_RDONLY);
    wasmos_sys_wasm_fs_request_init(&tty);
    wasmos_sys_wasm_fs_request_init(&text);
    wasmos_sys_wasm_fs_request_init(&link);
    wasmos_sys_wasm_fs_request_init(&cwd);
    wasmos_future_t* ft =
        wasmos_sys_wasm_fs_read_async(&loop, &tty, ep(), fd, got_tty, (int32_t)sizeof(got_tty));
    spin(&loop, 4);
    uint32_t n = path_record(rec, "/etc/text");
    wasmos_future_t* fx = wasmos_sys_wasm_fs_request_send(
        &loop, &text, ep(), FS_IPC_READ_PATH_REQ, rec, n, got_text, sizeof(got_text));
    n = path_record(rec, "/link");
    wasmos_future_t* fl = wasmos_sys_wasm_fs_request_send(
        &loop, &link, ep(), FS_IPC_READLINK_REQ, rec, n, got_link, sizeof(got_link));
    n = path_record(rec, "/dir");
    wasmos_future_t* fc = wasmos_sys_wasm_fs_request_send(
        &loop, &cwd, ep(), FS_IPC_CHDIR_REQ, rec, n, got_cwd, sizeof(got_cwd));
    const int requests = g_fsh_requests;
    spin(&loop, 8);
    CHECK(g_fsh_requests == requests, "nothing goes while the read buffer is held");
    CHECK(!wasmos_future_poll(fx, &status, &value) && !wasmos_future_poll(fl, &status, &value) &&
              !wasmos_future_poll(fc, &status, &value),
          "all three wait");
    fsh_answer_next(5, 0, 0, 0, "hello", 5);
    fsh_answer_next(6, 0, 0, 0, "/files", 6);
    fsh_answer_next(4, 0, 0, 0, "/dir", 4);
    fsh_type("/tty", "k", 1);
    CHECK(settle(&loop, ft) && wasmos_sys_wasm_fs_request_result(&tty, NULL) == 1,
          "the stream READ takes its byte");
    CHECK(settle(&loop, fx) && settle(&loop, fl) && settle(&loop, fc), "all three settle");
    CHECK(wasmos_sys_wasm_fs_request_result(&text, NULL) == 5 && memcmp(got_text, "hello", 5) == 0,
          "the READ_PATH gets its answer");
    CHECK(wasmos_sys_wasm_fs_request_result(&link, NULL) == 6 && memcmp(got_link, "/files", 6) == 0,
          "the READLINK gets its answer");
    CHECK(wasmos_sys_wasm_fs_request_result(&cwd, NULL) == 4 && memcmp(got_cwd, "/dir", 4) == 0,
          "the CHDIR gets its answer");
}

/* fs-manager's end while a stream READ holds the read buffer and a READ_PATH
 * waits for it: both reject WASMOS_PEER_GONE. */
static void test_a_hangup_ends_the_waiting_requests_peer_gone(void) {
    static uint8_t got_text[64 * 1024];
    static uint8_t got_tty[64 * 1024];
    uint8_t rec[64];
    wasmos_sys_event_loop_t loop;
    wasmos_sys_wasm_fs_request_t tty;
    wasmos_sys_wasm_fs_request_t text;
    fsh_reset();
    fsh_file_stream("/tty");
    loop_new(&loop);
    const int32_t fd = open_on(&loop, "/tty", O_RDONLY);
    wasmos_sys_wasm_fs_request_init(&tty);
    wasmos_sys_wasm_fs_request_init(&text);
    wasmos_future_t* ft =
        wasmos_sys_wasm_fs_read_async(&loop, &tty, ep(), fd, got_tty, (int32_t)sizeof(got_tty));
    spin(&loop, 4);
    const uint32_t n = path_record(rec, "/etc/text");
    wasmos_future_t* fx = wasmos_sys_wasm_fs_request_send(
        &loop, &text, ep(), FS_IPC_READ_PATH_REQ, rec, n, got_text, sizeof(got_text));
    fsh_end();
    CHECK(settle(&loop, ft) && settle(&loop, fx), "both settle");
    CHECK(wasmos_sys_wasm_fs_request_result(&tty, NULL) == WASMOS_PEER_GONE,
          "the stream READ is PEER_GONE");
    CHECK(wasmos_sys_wasm_fs_request_result(&text, NULL) == WASMOS_PEER_GONE,
          "the waiting READ_PATH is PEER_GONE");
}

/* A second READ of a stream while one waits is refused FS_BUSY, final: one
 * submission. */
static void test_a_second_stream_read_is_busy(void) {
    uint8_t a[16];
    uint8_t b[16];
    wasmos_sys_event_loop_t loop;
    wasmos_sys_wasm_fs_request_t ra;
    wasmos_sys_wasm_fs_request_t rb;
    fsh_reset();
    fsh_file_stream("/tty");
    loop_new(&loop);
    const int32_t fd = open_on(&loop, "/tty", O_RDONLY);
    wasmos_sys_wasm_fs_request_init(&ra);
    wasmos_sys_wasm_fs_request_init(&rb);
    wasmos_future_t* fa = wasmos_sys_wasm_fs_read_async(&loop, &ra, ep(), fd, a, sizeof(a));
    spin(&loop, 4);
    const int requests = g_fsh_requests;
    wasmos_future_t* fb = wasmos_sys_wasm_fs_read_async(&loop, &rb, ep(), fd, b, sizeof(b));
    CHECK(settle(&loop, fb), "the second READ settles");
    CHECK(wasmos_sys_wasm_fs_request_result(&rb, NULL) == WASMOS_ERR_FS_BUSY, "it is BUSY");
    CHECK(g_fsh_requests == requests + 1, "submitted once");
    fsh_type("/tty", "x", 1);
    CHECK(settle(&loop, fa) && wasmos_sys_wasm_fs_request_result(&ra, NULL) == 1 && a[0] == 'x',
          "the first READ takes the byte");
}

/* A loop initialised again over another receiver is a new loop: the old
 * loop's fs channel is closed, so fs-manager drops it, and its idle read
 * buffer is released. */
static void test_a_new_loop_at_the_address_closes_the_old_channel(void) {
    static uint8_t content[64 * 1024];
    static uint8_t got[sizeof(content)];
    wasmos_sys_event_loop_t loop;
    wasmos_sys_wasm_fs_request_t r;
    fsh_reset();
    fsh_file_set("/big", content, sizeof(content));
    loop_new(&loop);
    const int32_t fd = open_on(&loop, "/big", O_RDONLY);
    wasmos_sys_wasm_fs_request_init(&r);
    wasmos_future_t* f =
        wasmos_sys_wasm_fs_read_async(&loop, &r, ep(), fd, got, (int32_t)sizeof(got));
    CHECK(settle(&loop, f) && wasmos_sys_wasm_fs_request_result(&r, NULL) == (int32_t)sizeof(got),
          "the large read completes");
    const uint32_t io = newest_buf(WASMOS_SYS_FS_IO_MIN);
    CHECK(io != 0u && lent(io) != NULL, "through a read buffer lent to fs-manager");
    loop_new(&loop);
    f = wasmos_sys_wasm_fs_stat_async(&loop, &r, ep(), "/big", 0);
    CHECK(settle(&loop, f) && wasmos_sys_wasm_fs_request_result(&r, NULL) == (int32_t)sizeof(got),
          "the new loop's stat completes");
    spin(&loop, 4);
    CHECK(g_fsh_opens == 2, "over a second channel");
    CHECK(g_fsh_drops == 1, "fs-manager dropped the old loop's channel");
    CHECK(sim_buf(&g_sim, io) == NULL, "the old read buffer is released");
}

/* fs-manager restarted while a stream READ holds the read buffer and a
 * READ_PATH waits for it: a request naming the new endpoint closes the old
 * channel, both old requests reject WASMOS_PEER_GONE, and the old read buffer
 * is released once the old channel has ended. */
static void test_a_replaced_fs_manager_ends_the_old_requests_peer_gone(void) {
    static uint8_t got_text[64 * 1024];
    static uint8_t got_tty[64 * 1024];
    uint8_t rec[64];
    wasmos_sys_event_loop_t loop;
    wasmos_sys_wasm_fs_request_t tty;
    wasmos_sys_wasm_fs_request_t text;
    wasmos_sys_wasm_fs_request_t r;
    fsh_reset();
    fsh_file_stream("/tty");
    fsh_file_set("/file", "abcd", 4);
    loop_new(&loop);
    const int32_t fd = open_on(&loop, "/tty", O_RDONLY);
    wasmos_sys_wasm_fs_request_init(&tty);
    wasmos_sys_wasm_fs_request_init(&text);
    wasmos_sys_wasm_fs_request_init(&r);
    wasmos_future_t* ft =
        wasmos_sys_wasm_fs_read_async(&loop, &tty, ep(), fd, got_tty, (int32_t)sizeof(got_tty));
    spin(&loop, 4);
    const uint32_t io = newest_buf(WASMOS_SYS_FS_IO_MIN);
    const uint32_t n = path_record(rec, "/etc/text");
    wasmos_future_t* fx = wasmos_sys_wasm_fs_request_send(
        &loop, &text, ep(), FS_IPC_READ_PATH_REQ, rec, n, got_text, sizeof(got_text));
    fsh_restart();
    wasmos_future_t* f = wasmos_sys_wasm_fs_stat_async(&loop, &r, ep(), "/file", 0);
    CHECK(settle(&loop, f) && wasmos_sys_wasm_fs_request_result(&r, NULL) == 4,
          "the stat to the new fs-manager completes");
    CHECK(settle(&loop, ft) && settle(&loop, fx), "both old requests settle");
    CHECK(wasmos_sys_wasm_fs_request_result(&tty, NULL) == WASMOS_PEER_GONE,
          "the stream READ is PEER_GONE");
    CHECK(wasmos_sys_wasm_fs_request_result(&text, NULL) == WASMOS_PEER_GONE,
          "the waiting READ_PATH is PEER_GONE");
    spin(&loop, 4);
    CHECK(io != 0u && sim_buf(&g_sim, io) == NULL, "the old read buffer is released");
}

/* A loop whose fs channel's client lost the loop (another receiver's client
 * took the loop's place, then the loop came back over the first receiver):
 * the next request opens a new channel rather than one whose completions no
 * poll would take. */
static void test_a_channel_whose_client_lost_its_loop_is_replaced(void) {
    wasmos_sys_event_loop_t loop;
    wasmos_sys_wasm_fs_request_t r;
    wasmos_sys_chan_t other;
    wasmos_sys_chan_wait_t wait;
    fsh_reset();
    fsh_file_set("/file", "abcd", 4);
    const int32_t first = wasmos_ipc_create_endpoint();
    wasmos_sys_event_loop_init(&loop, first, 100);
    wasmos_sys_wasm_fs_request_init(&r);
    wasmos_future_t* f = wasmos_sys_wasm_fs_stat_async(&loop, &r, ep(), "/file", 0);
    CHECK(settle(&loop, f) && wasmos_sys_wasm_fs_request_result(&r, NULL) == 4,
          "the first stat completes");
    loop_new(&loop);
    memset(&other, 0, sizeof(other));
    const wasmos_sys_chan_params_t params = {.sq_bytes = 4096u,
                                             .cq_entries = 8u,
                                             .inline_bytes = 64u,
                                             .max_request = 1024u,
                                             .result_bytes = 4096u};
    f = wasmos_sys_chan_open(&loop, &other, &wait, ep(), CHAN_PROTOCOL_FS, &params, 0);
    CHECK(settle(&loop, f), "another channel opens on the loop over another receiver");
    wasmos_sys_event_loop_init(&loop, first, 100);
    f = wasmos_sys_wasm_fs_stat_async(&loop, &r, ep(), "/file", 0);
    CHECK(settle(&loop, f) && wasmos_sys_wasm_fs_request_result(&r, NULL) == 4,
          "a stat on the loop over the first receiver completes");
    CHECK(g_fsh_opens == 3, "over a new fs channel");
}

/* A READ finding no read buffer to be had (the acquire refused) asks for
 * what a slice holds; a request that cannot go short rejects with the
 * acquire's code. */
static void test_a_read_without_a_read_buffer_goes_short(void) {
    static uint8_t content[64 * 1024];
    static uint8_t got[sizeof(content)];
    uint8_t rec[64];
    wasmos_sys_event_loop_t loop;
    wasmos_sys_wasm_fs_request_t r;
    for (uint32_t i = 0; i < sizeof(content); ++i) {
        content[i] = (uint8_t)(i * 11u + (i >> 8));
    }
    fsh_reset();
    fsh_file_set("/big", content, sizeof(content));
    loop_new(&loop);
    const int32_t fd = open_on(&loop, "/big", O_RDONLY);
    wasmos_sys_wasm_fs_request_init(&r);
    g_fsh_acquire_fail = WASMOS_NOMEM;
    wasmos_future_t* f =
        wasmos_sys_wasm_fs_read_async(&loop, &r, ep(), fd, got, (int32_t)sizeof(got));
    CHECK(settle(&loop, f), "the read settles");
    const int32_t n = wasmos_sys_wasm_fs_request_result(&r, NULL);
    CHECK(n == (int32_t)WASMOS_SYS_FS_SLICE_MAX, "it goes short");
    CHECK(n > 0 && memcmp(got, content, (size_t)n) == 0, "with the file's bytes");
    g_fsh_acquire_fail = WASMOS_NOMEM;
    const uint32_t len = path_record(rec, "/big");
    f = wasmos_sys_wasm_fs_request_send(
        &loop, &r, ep(), FS_IPC_READ_PATH_REQ, rec, len, got, sizeof(got));
    CHECK(settle(&loop, f), "the READ_PATH settles");
    CHECK(wasmos_sys_wasm_fs_request_result(&r, NULL) == WASMOS_NOMEM,
          "it rejects with the acquire's code");
}

/* Growing the read buffer while fs-manager's side of the old one is DMA
 * mapped: the old buffer is kept until its unborrow goes through at a later
 * client poll, then released. */
static void test_a_dma_mapped_read_buffer_is_kept_until_unborrowed(void) {
    static uint8_t content[192 * 1024];
    static uint8_t got[sizeof(content)];
    wasmos_sys_event_loop_t loop;
    wasmos_sys_wasm_fs_request_t r;
    fsh_reset();
    fsh_file_set("/big", content, sizeof(content));
    loop_new(&loop);
    const int32_t fd = open_on(&loop, "/big", O_RDONLY);
    wasmos_sys_wasm_fs_request_init(&r);
    wasmos_future_t* f = wasmos_sys_wasm_fs_read_async(&loop, &r, ep(), fd, got, 64 * 1024);
    CHECK(settle(&loop, f) && wasmos_sys_wasm_fs_request_result(&r, NULL) == 64 * 1024,
          "a 64 KiB read completes");
    const uint32_t io = newest_buf(WASMOS_SYS_FS_IO_MIN);
    sborrow_t* b = io ? lent(io) : NULL;
    CHECK(b != NULL, "through a lent read buffer");
    if (!b) {
        return;
    }
    b->dma_mapped = 1;
    f = wasmos_sys_wasm_fs_read_async(&loop, &r, ep(), fd, got, 128 * 1024);
    CHECK(settle(&loop, f) && wasmos_sys_wasm_fs_request_result(&r, NULL) == 128 * 1024,
          "a 128 KiB read completes through a larger buffer");
    CHECK(sim_buf(&g_sim, io) != NULL, "the mapped buffer is not released");
    b->dma_mapped = 0;
    f = wasmos_sys_wasm_fs_stat_async(&loop, &r, ep(), "/big", 0);
    CHECK(settle(&loop, f), "a later request settles");
    CHECK(sim_buf(&g_sim, io) == NULL, "the client poll it ran unborrowed and released it");
}

/* fs-manager ends while the unborrow of a given-back read buffer is refused
 * (DMA mapped): the borrow went with fs-manager, so the buffer is released at
 * the hangup. */
static void test_a_dma_mapped_read_buffer_is_released_at_the_hangup(void) {
    static uint8_t content[192 * 1024];
    static uint8_t got[sizeof(content)];
    wasmos_sys_event_loop_t loop;
    wasmos_sys_wasm_fs_request_t r;
    fsh_reset();
    fsh_file_set("/big", content, sizeof(content));
    loop_new(&loop);
    const int32_t fd = open_on(&loop, "/big", O_RDONLY);
    wasmos_sys_wasm_fs_request_init(&r);
    wasmos_future_t* f = wasmos_sys_wasm_fs_read_async(&loop, &r, ep(), fd, got, 64 * 1024);
    CHECK(settle(&loop, f), "a 64 KiB read completes");
    const uint32_t io = newest_buf(WASMOS_SYS_FS_IO_MIN);
    sborrow_t* b = io ? lent(io) : NULL;
    CHECK(b != NULL, "through a lent read buffer");
    if (!b) {
        return;
    }
    b->dma_mapped = 1;
    f = wasmos_sys_wasm_fs_read_async(&loop, &r, ep(), fd, got, 128 * 1024);
    CHECK(settle(&loop, f), "a 128 KiB read completes through a larger buffer");
    CHECK(sim_buf(&g_sim, io) != NULL, "the mapped buffer is kept");
    fsh_end();
    spin(&loop, 8);
    CHECK(sim_buf(&g_sim, io) == NULL, "it is released at fs-manager's end");
}

static int run_case(const char* name, void (*fn)(void)) {
    fflush(NULL);
    int pid = fork();
    if (pid == 0) {
        fn();
        printf("  %s: %d checks, %d failures\n", name, g_checks, g_failures);
        fflush(NULL);
        _exit(g_failures ? 1 : 0);
    }
    int status = 0;
    if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0) {
        printf("  [FAIL] %s\n", name);
        return 1;
    }
    return 0;
}

#define RUN(fn) run_case(#fn, fn)

int main(void) {
    int failed = 0;
    printf("test_libsys_fs\n");
    failed += RUN(test_a_request_resolves_with_its_reply);
    failed += RUN(test_a_refusal_rejects_with_its_code);
    failed += RUN(test_an_ended_fs_manager_is_peer_gone);
    failed += RUN(test_a_restarted_fs_manager_gets_a_new_channel);
    failed += RUN(test_each_loop_has_its_own_channel);
    failed += RUN(test_a_read_finding_the_buffer_held_goes_short);
    failed += RUN(test_a_large_write_lands);
    failed += RUN(test_two_large_writes_at_once_both_land);
    failed += RUN(test_requests_waiting_for_the_read_buffer_go_in_turn);
    failed += RUN(test_a_hangup_ends_the_waiting_requests_peer_gone);
    failed += RUN(test_a_second_stream_read_is_busy);
    failed += RUN(test_a_new_loop_at_the_address_closes_the_old_channel);
    failed += RUN(test_a_replaced_fs_manager_ends_the_old_requests_peer_gone);
    failed += RUN(test_a_channel_whose_client_lost_its_loop_is_replaced);
    failed += RUN(test_a_read_without_a_read_buffer_goes_short);
    failed += RUN(test_a_dma_mapped_read_buffer_is_kept_until_unborrowed);
    failed += RUN(test_a_dma_mapped_read_buffer_is_released_at_the_hangup);
    printf("test_libsys_fs: %s\n", failed ? "FAILED" : "ok");
    return failed ? 1 : 0;
}
