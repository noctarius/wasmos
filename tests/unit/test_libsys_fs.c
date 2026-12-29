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
 * channel to it.
 *
 * Regression: #1201 -- a request naming fs-manager's OLD endpoint, sent by a
 * client that cached it before a restart, retired the loop's live channel to
 * the new fs-manager, so the requests in flight on it ended WASMOS_PEER_GONE
 * although that fs-manager was alive. A request naming an endpoint the kernel
 * no longer has is refused WASMOS_PEER_GONE and leaves the live channel and
 * its requests alone.
 *
 * The callback form and the cancel: a callback-form request's callback runs
 * once, from a poll of its loop, never inside its send; a refused send runs
 * none; a cancel ends a request waiting for its channel, or one on it, once,
 * before it returns, and its late completion changes nothing; a cancel from
 * one callback of a request ended in the same batch runs that request's
 * callback before it returns; a send from a callback runs no other
 * request's callback. What a
 * cancelled request held -- the layer's record, the channel library's op,
 * its slice, the loop's read buffer -- is given back once the late
 * completion arrives (the heap check runs in the ASan arm). */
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

/* ASan's count of the bytes the process holds; 0 outside the ASan arm, where
 * the heap checks hold trivially. */
#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define FS_TEST_ASAN 1
#endif
#endif
#if defined(__SANITIZE_ADDRESS__)
#define FS_TEST_ASAN 1
#endif
#ifdef FS_TEST_ASAN
#include <sanitizer/allocator_interface.h>
#endif

static size_t heap_bytes(void) {
#ifdef FS_TEST_ASAN
    return __sanitizer_get_current_allocated_bytes();
#else
    return 0u;
#endif
}

/* A callback-form request's ends, as its callback saw them. */
typedef struct {
    int calls;
    int32_t status;
    int32_t arg0;
    uint8_t idle; /* the record was idle when the callback ran */
    uint8_t in_send;
} ends_t;

static int g_in_send;

static void on_done(void* user, wasmos_sys_wasm_fs_request_t* request, int32_t status) {
    ends_t* e = user;
    e->calls++;
    e->status = status;
    e->arg0 = request->reply.arg0;
    e->idle = request->state == WASMOS_SYS_FS_REQUEST_IDLE;
    e->in_send = (uint8_t)g_in_send;
}

/* A callback-form STAT runs its callback once, from a poll of its loop and
 * not inside the send, with 0 and the reply words, its record idle; the
 * future settles as well. */
static void test_a_callback_request_runs_its_callback_once(void) {
    wasmos_sys_event_loop_t loop;
    wasmos_sys_wasm_fs_request_t r;
    ends_t e = {0};
    int32_t status = -1;
    uintptr_t value = 0;
    fsh_reset();
    fsh_file_set("/file", "abcd", 4);
    loop_new(&loop);
    wasmos_sys_wasm_fs_request_init(&r);
    g_in_send = 1;
    const int32_t rc = wasmos_sys_wasm_fs_path_send_cb(
        &loop, &r, ep(), FS_IPC_STAT_REQ, "/file", 0, NULL, 0, on_done, &e);
    g_in_send = 0;
    CHECK(rc == 0, "the send is taken");
    CHECK(e.calls == 0, "the callback does not run inside the send");
    spin(&loop, 16);
    CHECK(e.calls == 1, "the callback runs once");
    CHECK(e.status == 0 && e.arg0 == 4, "with 0 and the size");
    CHECK(e.idle && !e.in_send, "from a poll, its record idle");
    CHECK(wasmos_future_poll(&r.future, &status, &value) && status == 0, "the future resolved");
    spin(&loop, 8);
    CHECK(e.calls == 1, "and never again");
}

/* A chain: each callback sends its record again from inside the callback,
 * until three STATs have ended. */
typedef struct {
    wasmos_sys_event_loop_t* loop;
    int calls;
    int32_t last_status;
    int32_t resend_rc;
} chain_t;

static void on_chain(void* user, wasmos_sys_wasm_fs_request_t* request, int32_t status) {
    chain_t* c = user;
    c->calls++;
    c->last_status = status;
    if (c->calls < 3) {
        c->resend_rc = wasmos_sys_wasm_fs_path_send_cb(
            c->loop, request, ep(), FS_IPC_STAT_REQ, "/file", 0, NULL, 0, on_chain, c);
    }
}

/* A callback sends its own record again: each send is taken and ends once. */
static void test_a_callback_sends_its_record_again(void) {
    wasmos_sys_event_loop_t loop;
    wasmos_sys_wasm_fs_request_t r;
    fsh_reset();
    fsh_file_set("/file", "abcd", 4);
    loop_new(&loop);
    wasmos_sys_wasm_fs_request_init(&r);
    chain_t c = {.loop = &loop};
    CHECK(wasmos_sys_wasm_fs_path_send_cb(
              &loop, &r, ep(), FS_IPC_STAT_REQ, "/file", 0, NULL, 0, on_chain, &c) == 0,
          "the first stat is taken");
    spin(&loop, 32);
    CHECK(c.calls == 3 && c.last_status == 0 && c.resend_rc == 0,
          "three stats, each taken from the previous one's callback, ended once each");
    CHECK(r.state == WASMOS_SYS_FS_REQUEST_IDLE && r.reply.arg0 == 4, "the record is idle");
}

/* A callback-form send the layer refuses returns its code and runs no
 * callback: an empty path, a path too long, a record in flight, no
 * callback. */
static void test_a_refused_callback_send_runs_no_callback(void) {
    static char long_path[WASMOS_SYS_FS_CHAN_MAX_REQUEST + 8];
    wasmos_sys_event_loop_t loop;
    wasmos_sys_wasm_fs_request_t r;
    wasmos_sys_wasm_fs_request_t s;
    ends_t e = {0};
    ends_t f = {0};
    fsh_reset();
    fsh_file_set("/file", "abcd", 4);
    loop_new(&loop);
    wasmos_sys_wasm_fs_request_init(&r);
    wasmos_sys_wasm_fs_request_init(&s);
    memset(long_path, 'a', sizeof(long_path) - 1u);
    long_path[0] = '/';
    CHECK(wasmos_sys_wasm_fs_path_send_cb(
              &loop, &r, ep(), FS_IPC_STAT_REQ, "", 0, NULL, 0, on_done, &e) ==
              WASMOS_ERR_FS_BAD_ARGS,
          "an empty path is BAD_ARGS");
    CHECK(wasmos_sys_wasm_fs_path_send_cb(
              &loop, &r, ep(), FS_IPC_STAT_REQ, long_path, 0, NULL, 0, on_done, &e) ==
              WASMOS_ERR_FS_PATH_TOO_LONG,
          "a path too long is PATH_TOO_LONG");
    CHECK(wasmos_sys_wasm_fs_path_send_cb(
              &loop, &s, ep(), FS_IPC_STAT_REQ, "/file", 0, NULL, 0, NULL, NULL) ==
              WASMOS_ERR_FS_BAD_ARGS,
          "no callback is BAD_ARGS");
    CHECK(wasmos_sys_wasm_fs_path_send_cb(
              &loop, &s, ep(), FS_IPC_STAT_REQ, "/file", 0, NULL, 0, on_done, &f) == 0,
          "a stat is taken");
    CHECK(wasmos_sys_wasm_fs_path_send_cb(
              &loop, &s, ep(), FS_IPC_STAT_REQ, "/file", 0, NULL, 0, on_done, &e) ==
              WASMOS_ERR_FS_BAD_ARGS,
          "a record in flight is BAD_ARGS");
    spin(&loop, 16);
    CHECK(e.calls == 0, "no refused send ran a callback");
    CHECK(f.calls == 1 && f.status == 0 && f.arg0 == 4, "the stat taken ended once");
}

/* A READ_PATH waiting for the read buffer, which a stream READ holds, is
 * cancelled: its callback runs once, with WASMOS_ERR_CHAN_CANCELLED, before
 * the cancel returns, and it never reaches fs-manager. A second cancel and
 * the stream READ's end change nothing. */
static void test_a_cancel_ends_a_waiting_request_once(void) {
    static uint8_t got_text[64 * 1024];
    static uint8_t got_tty[64 * 1024];
    uint8_t rec[64];
    wasmos_sys_event_loop_t loop;
    wasmos_sys_wasm_fs_request_t tty;
    wasmos_sys_wasm_fs_request_t text;
    ends_t e = {0};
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
    CHECK(wasmos_sys_wasm_fs_request_send_cb(&loop,
                                             &text,
                                             ep(),
                                             FS_IPC_READ_PATH_REQ,
                                             rec,
                                             n,
                                             got_text,
                                             sizeof(got_text),
                                             on_done,
                                             &e) == 0,
          "the READ_PATH is taken");
    spin(&loop, 4);
    CHECK(e.calls == 0 && text.state == WASMOS_SYS_FS_REQUEST_WAITING, "it waits");
    const int requests = g_fsh_requests;
    wasmos_sys_wasm_fs_request_cancel(&text);
    CHECK(e.calls == 1 && e.status == WASMOS_ERR_CHAN_CANCELLED && e.idle,
          "the cancel ends it once, CANCELLED, before it returns");
    wasmos_sys_wasm_fs_request_cancel(&text);
    fsh_type("/tty", "k", 1);
    CHECK(settle(&loop, ft) && wasmos_sys_wasm_fs_request_result(&tty, NULL) == 1,
          "the stream READ takes its byte");
    spin(&loop, 8);
    CHECK(e.calls == 1, "nothing ends it again");
    CHECK(g_fsh_requests == requests, "the READ_PATH never reached fs-manager");
}

/* A stream READ on the channel (a slice result) is cancelled: its callback
 * runs once, CANCELLED, before the cancel returns, and its late completion
 * writes nothing into its dst and runs nothing. The record takes the next
 * request at once, and what the cancelled one held is given back. */
static void test_a_cancel_ends_a_request_on_the_channel_once(void) {
    uint8_t got[16];
    wasmos_sys_event_loop_t loop;
    wasmos_sys_wasm_fs_request_t r;
    ends_t e = {0};
    ends_t warm = {0};
    fsh_reset();
    fsh_file_stream("/tty");
    fsh_file_set("/file", "abcd", 4);
    loop_new(&loop);
    const int32_t fd = open_on(&loop, "/tty", O_RDONLY);
    wasmos_sys_wasm_fs_request_init(&r);
    /* One stream READ to its end first, so the channel's own lazily made
     * state exists before the heap is counted. */
    CHECK(wasmos_sys_wasm_fs_request_send_cb(&loop,
                                             &r,
                                             ep(),
                                             FS_IPC_READ_REQ,
                                             &(wasmos_fs_fd_req_t){.fd = (uint32_t)fd},
                                             sizeof(wasmos_fs_fd_req_t),
                                             got,
                                             sizeof(got),
                                             on_done,
                                             &warm) == 0,
          "the first READ is taken");
    spin(&loop, 4);
    fsh_type("/tty", "w", 1);
    spin(&loop, 8);
    CHECK(warm.calls == 1 && warm.arg0 == 1, "the first READ ends with its byte");
    const size_t heap = heap_bytes();
    memset(got, 0xEE, sizeof(got));
    CHECK(wasmos_sys_wasm_fs_request_send_cb(&loop,
                                             &r,
                                             ep(),
                                             FS_IPC_READ_REQ,
                                             &(wasmos_fs_fd_req_t){.fd = (uint32_t)fd},
                                             sizeof(wasmos_fs_fd_req_t),
                                             got,
                                             sizeof(got),
                                             on_done,
                                             &e) == 0,
          "the READ is taken");
    spin(&loop, 4);
    CHECK(e.calls == 0 && r.state == WASMOS_SYS_FS_REQUEST_SUBMITTED, "it is on the channel");
    wasmos_sys_wasm_fs_request_cancel(&r);
    CHECK(e.calls == 1 && e.status == WASMOS_ERR_CHAN_CANCELLED && e.idle,
          "the cancel ends it once, CANCELLED, before it returns");
    fsh_type("/tty", "x", 1);
    spin(&loop, 8);
    CHECK(e.calls == 1, "its late completion ends nothing");
    CHECK(got[0] == 0xEE, "and writes nothing into its dst");
    /* The stub's stream keeps the byte typed. */
    CHECK(heap_bytes() == (heap ? heap + 1u : 0u), "what it held is given back");
    ends_t next = {0};
    CHECK(wasmos_sys_wasm_fs_path_send_cb(
              &loop, &r, ep(), FS_IPC_STAT_REQ, "/file", 0, NULL, 0, on_done, &next) == 0,
          "the record takes the next request");
    spin(&loop, 16);
    CHECK(next.calls == 1 && next.status == 0 && next.arg0 == 4, "which ends once");
}

/* A large stream READ holding the loop's read buffer is cancelled: its
 * future rejects CANCELLED before the cancel returns, and the record and its
 * dst are the caller's again. The layer keeps the buffer until the late
 * completion -- a large READ meanwhile goes short -- and then gives it back:
 * the next large READ takes the whole file, and nothing reached the
 * cancelled READ's dst. */
static void test_a_cancel_of_a_read_holding_the_read_buffer(void) {
    static uint8_t content[64 * 1024];
    static uint8_t got_tty[64 * 1024];
    static uint8_t got[64 * 1024];
    wasmos_sys_event_loop_t loop;
    wasmos_sys_wasm_fs_request_t tty;
    wasmos_sys_wasm_fs_request_t r;
    int32_t status = 0;
    uintptr_t value = 0;
    for (uint32_t i = 0; i < sizeof(content); ++i) {
        content[i] = (uint8_t)(i * 11u + (i >> 8));
    }
    fsh_reset();
    fsh_file_stream("/tty");
    fsh_file_set("/big", content, sizeof(content));
    loop_new(&loop);
    const int32_t tfd = open_on(&loop, "/tty", O_RDONLY);
    const int32_t warm_fd = open_on(&loop, "/big", O_RDONLY);
    const int32_t short_fd = open_on(&loop, "/big", O_RDONLY);
    const int32_t whole_fd = open_on(&loop, "/big", O_RDONLY);
    wasmos_sys_wasm_fs_request_init(&tty);
    wasmos_sys_wasm_fs_request_init(&r);
    /* One large READ to its end first: the read buffer exists before the heap
     * is counted. */
    wasmos_future_t* f =
        wasmos_sys_wasm_fs_read_async(&loop, &r, ep(), warm_fd, got, (int32_t)sizeof(got));
    CHECK(settle(&loop, f) && wasmos_sys_wasm_fs_request_result(&r, NULL) == (int32_t)sizeof(got),
          "a large READ takes the whole file");
    const size_t heap = heap_bytes();
    memset(got_tty, 0xEE, sizeof(got_tty));
    wasmos_future_t* ft =
        wasmos_sys_wasm_fs_read_async(&loop, &tty, ep(), tfd, got_tty, (int32_t)sizeof(got_tty));
    spin(&loop, 4);
    wasmos_sys_wasm_fs_request_cancel(&tty);
    CHECK(wasmos_future_poll(ft, &status, &value) && status == WASMOS_ERR_CHAN_CANCELLED,
          "the cancel rejects it CANCELLED before it returns");
    CHECK(tty.state == WASMOS_SYS_FS_REQUEST_IDLE, "its record is idle");
    f = wasmos_sys_wasm_fs_read_async(&loop, &r, ep(), short_fd, got, (int32_t)sizeof(got));
    CHECK(settle(&loop, f) &&
              wasmos_sys_wasm_fs_request_result(&r, NULL) == (int32_t)WASMOS_SYS_FS_SLICE_MAX,
          "the buffer stays held: a large READ goes short");
    fsh_type("/tty", "late", 4);
    spin(&loop, 8);
    CHECK(got_tty[0] == 0xEE, "the late completion reaches nothing of the caller's");
    memset(got, 0, sizeof(got));
    f = wasmos_sys_wasm_fs_read_async(&loop, &r, ep(), whole_fd, got, (int32_t)sizeof(got));
    CHECK(settle(&loop, f), "a READ after the late completion settles");
    CHECK(wasmos_sys_wasm_fs_request_result(&r, NULL) == (int32_t)sizeof(content),
          "with the read buffer again: the whole file in one READ");
    CHECK(memcmp(got, content, sizeof(content)) == 0, "its bytes");
    /* The stub's stream keeps the bytes typed. */
    CHECK(heap_bytes() == (heap ? heap + 4u : 0u), "what the cancelled READ held is given back");
}

/* A cancel of a request that ended, of an idle record and of NULL changes
 * nothing. */
static void test_a_cancel_of_an_ended_request_changes_nothing(void) {
    wasmos_sys_event_loop_t loop;
    wasmos_sys_wasm_fs_request_t r;
    wasmos_sys_wasm_fs_request_t idle;
    ends_t e = {0};
    fsh_reset();
    fsh_file_set("/file", "abcd", 4);
    loop_new(&loop);
    wasmos_sys_wasm_fs_request_init(&r);
    wasmos_sys_wasm_fs_request_init(&idle);
    CHECK(wasmos_sys_wasm_fs_path_send_cb(
              &loop, &r, ep(), FS_IPC_STAT_REQ, "/file", 0, NULL, 0, on_done, &e) == 0,
          "the stat is taken");
    spin(&loop, 16);
    wasmos_sys_wasm_fs_request_cancel(&r);
    wasmos_sys_wasm_fs_request_cancel(&idle);
    wasmos_sys_wasm_fs_request_cancel(NULL);
    CHECK(e.calls == 1 && e.status == 0, "the stat ended once, with 0");
    CHECK(wasmos_sys_wasm_fs_request_result(&r, NULL) == 4, "and keeps its result");
    CHECK(wasmos_sys_wasm_fs_request_result(&idle, NULL) == WASMOS_AGAIN, "the idle record too");
}

/* Two callback-form requests that end in one batch: `first`'s callback runs
 * with `second`'s still to run, and acts on `second` from inside it. */
typedef struct {
    wasmos_sys_event_loop_t* loop;
    wasmos_sys_wasm_fs_request_t* second;
    ends_t* second_ends;
    int calls;
    int second_calls_before; /* second's callbacks when first's began */
    int second_calls_after;  /* second's callbacks when first's act returned */
    wasmos_sys_wasm_fs_request_t resend;
} batch_t;

/* Both requests wait for a channel whose open the hangup fails: one batch of
 * ends, `first` before `second`. */
static void batch_two_waiting(wasmos_sys_event_loop_t* loop, wasmos_sys_wasm_fs_request_t* first,
                              wasmos_sys_wasm_fs_request_t* second,
                              wasmos_sys_wasm_fs_done_fn first_done, batch_t* b, ends_t* e) {
    wasmos_sys_wasm_fs_request_init(first);
    wasmos_sys_wasm_fs_request_init(second);
    CHECK(wasmos_sys_wasm_fs_path_send_cb(
              loop, first, ep(), FS_IPC_STAT_REQ, "/file", 0, NULL, 0, first_done, b) == 0,
          "the first stat is taken");
    CHECK(wasmos_sys_wasm_fs_path_send_cb(
              loop, second, ep(), FS_IPC_STAT_REQ, "/file", 0, NULL, 0, on_done, e) == 0,
          "the second stat is taken");
    fsh_end();
    spin(loop, 16);
}

static void on_first_cancels_second(void* user, wasmos_sys_wasm_fs_request_t* request,
                                    int32_t status) {
    batch_t* b = user;
    (void)request;
    (void)status;
    b->calls++;
    b->second_calls_before = b->second_ends->calls;
    wasmos_sys_wasm_fs_request_cancel(b->second);
    b->second_calls_after = b->second_ends->calls;
}

/* A cancel from one request's callback of a request that ended in the same
 * batch, its callback not yet run, runs that callback before the cancel
 * returns, with the code it ended with, and never again: the record is the
 * caller's once the cancel returns, free to reuse or to free. */
static void test_a_cancel_of_an_ended_request_runs_its_callback_first(void) {
    wasmos_sys_event_loop_t loop;
    wasmos_sys_wasm_fs_request_t first;
    wasmos_sys_wasm_fs_request_t second;
    ends_t e = {0};
    fsh_reset();
    fsh_file_set("/file", "abcd", 4);
    loop_new(&loop);
    batch_t b = {.loop = &loop, .second = &second, .second_ends = &e};
    batch_two_waiting(&loop, &first, &second, on_first_cancels_second, &b, &e);
    CHECK(b.calls == 1 && b.second_calls_before == 0,
          "the first callback ran with the second's still to run");
    CHECK(b.second_calls_after == 1, "the second's callback ran before the cancel returned");
    CHECK(e.calls == 1 && e.status == WASMOS_PEER_GONE && e.idle,
          "once, with the code it ended with, its record idle");
    CHECK(second.state == WASMOS_SYS_FS_REQUEST_IDLE, "the record is idle");
}

static void on_first_sends(void* user, wasmos_sys_wasm_fs_request_t* request, int32_t status) {
    batch_t* b = user;
    (void)request;
    (void)status;
    b->calls++;
    b->second_calls_before = b->second_ends->calls;
    wasmos_sys_wasm_fs_request_init(&b->resend);
    g_in_send = 1;
    (void)wasmos_sys_wasm_fs_path_send_cb(
        b->loop, &b->resend, ep(), FS_IPC_STAT_REQ, "/file", 0, NULL, 0, on_done, b->second_ends);
    g_in_send = 0;
    b->second_calls_after = b->second_ends->calls;
}

/* A send from one request's callback runs no other request's callback: the
 * rest of the batch runs after that callback returns. */
static void test_a_send_from_a_callback_runs_no_other_callback(void) {
    wasmos_sys_event_loop_t loop;
    wasmos_sys_wasm_fs_request_t first;
    wasmos_sys_wasm_fs_request_t second;
    ends_t e = {0};
    fsh_reset();
    fsh_file_set("/file", "abcd", 4);
    loop_new(&loop);
    batch_t b = {.loop = &loop, .second = &second, .second_ends = &e};
    batch_two_waiting(&loop, &first, &second, on_first_sends, &b, &e);
    CHECK(b.calls == 1 && b.second_calls_before == 0,
          "the first callback ran with the second's still to run");
    CHECK(b.second_calls_after == 0, "the second's callback did not run inside the send");
    CHECK(e.calls >= 1 && e.status == WASMOS_PEER_GONE, "it ran afterwards");
    CHECK(!e.in_send, "outside the send");
}

/* Regression: #1201 -- after a restart, a send naming the old fs-manager's
 * endpoint (a client that cached it) is refused WASMOS_PEER_GONE; the loop's
 * channel to the new fs-manager stays, and the READ in flight on it completes
 * with its data. */
static void test_a_send_naming_the_old_endpoint_leaves_the_live_channel(void) {
    static uint8_t got[64];
    wasmos_sys_event_loop_t loop;
    wasmos_sys_wasm_fs_request_t tty;
    wasmos_sys_wasm_fs_request_t stale;
    fsh_reset();
    fsh_file_stream("/tty");
    fsh_file_set("/file", "abcd", 4);
    loop_new(&loop);
    const int32_t old_ep = ep();
    fsh_restart();
    CHECK(ep() != old_ep, "fs-manager came back at another endpoint");
    const int32_t fd = open_on(&loop, "/tty", O_RDONLY);
    CHECK(fd >= 0, "the stream opens on the new fs-manager");
    wasmos_sys_wasm_fs_request_init(&tty);
    wasmos_sys_wasm_fs_request_init(&stale);
    wasmos_future_t* ft = wasmos_sys_wasm_fs_read_async(&loop, &tty, ep(), fd, got, 1);
    spin(&loop, 4);
    CHECK(tty.state == WASMOS_SYS_FS_REQUEST_SUBMITTED, "the READ waits on the live channel");
    wasmos_future_t* fs = wasmos_sys_wasm_fs_stat_async(&loop, &stale, old_ep, "/file", 0);
    CHECK(settle(&loop, fs) &&
              wasmos_sys_wasm_fs_request_result(&stale, NULL) == WASMOS_PEER_GONE,
          "the send naming the old endpoint is refused PEER_GONE");
    fsh_type("/tty", "k", 1);
    CHECK(settle(&loop, ft) && wasmos_sys_wasm_fs_request_result(&tty, NULL) == 1 && got[0] == 'k',
          "the READ on the live channel completes with its byte");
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
    failed += RUN(test_a_callback_request_runs_its_callback_once);
    failed += RUN(test_a_callback_sends_its_record_again);
    failed += RUN(test_a_refused_callback_send_runs_no_callback);
    failed += RUN(test_a_cancel_ends_a_waiting_request_once);
    failed += RUN(test_a_cancel_ends_a_request_on_the_channel_once);
    failed += RUN(test_a_cancel_of_a_read_holding_the_read_buffer);
    failed += RUN(test_a_cancel_of_an_ended_request_changes_nothing);
    failed += RUN(test_a_cancel_of_an_ended_request_runs_its_callback_first);
    failed += RUN(test_a_send_from_a_callback_runs_no_other_callback);
    failed += RUN(test_a_send_naming_the_old_endpoint_leaves_the_live_channel);
    printf("test_libsys_fs: %s\n", failed ? "FAILED" : "ok");
    return failed ? 1 : 0;
}
