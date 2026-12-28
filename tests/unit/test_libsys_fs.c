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
    printf("test_libsys_fs: %s\n", failed ? "FAILED" : "ok");
    return failed ? 1 : 0;
}
