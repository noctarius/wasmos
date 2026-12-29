/* test_libc_fs.c - how libc's file calls (src/libc/src/unistd.c) end against
 * an fs-manager that answers, refuses, ends or restarts, over the simulated
 * kernel of chan_sim.c (stub: fs_chan_host.c).
 *
 * unistd.c is compiled on the host with its POSIX names renamed (-Dopen=
 * libc_open ...; tests/unit/BUILD.py), so the harness keeps the host's own.
 * The calls run on libc's own event loop and its fs channel to the stub. Each
 * case runs in a child process, because libc's file client (its endpoint, its
 * loop and the loop's channel) lives as long as the process does.
 *
 * Regression: #673 -- every libc file call was a synchronous exchange: a send,
 * then a blocking receive on libc's reply endpoint that skipped every message
 * but the reply. A file call therefore waited in a receive rather than on an
 * event loop, and an fs-manager that ended while a request was outstanding
 * left the call waiting for a reply that could not come (its hangup was
 * skipped as "another request's reply"). The call waits on libc's own event
 * loop, parking on its select set, and fs-manager's end rejects the request
 * with WASMOS_PEER_GONE.
 *
 * Regression: #817 -- a request to an fs-manager that had ended was reported
 * as WASMOS_ERR_FS_BACKEND_IPC, though unistd.h and doc 14 promise
 * WASMOS_PEER_GONE for an fs-manager that has ended, and after fs-manager
 * restarted at a new endpoint calls went to the dead one. A call names
 * fs-manager's endpoint when it starts; a channel to an ended fs-manager is
 * WASMOS_PEER_GONE, and a channel to an endpoint fs-manager no longer has is
 * replaced by one to the current endpoint.
 *
 * The completion's packed code is what a call returns, and WASMOS_ERR_FS_BUSY
 * is final (docs/architecture/33-completion-ports.md, "Completion
 * encoding"). */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>

#include "fcntl.h"
#include "fs_chan_host.h"
#include "unistd.h"
#include "wasmos_driver_abi.h"

/* The host's, which WASMOS libc's <unistd.h> does not declare. */
int fork(void);
void _exit(int status) __attribute__((noreturn));

static int g_failures;
static int g_checks;

/* libc's file client lives as long as its process and has no teardown. */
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

/* Regression: #673. fs-manager ends while a close is outstanding: the call
 * returns WASMOS_PEER_GONE instead of waiting for an answer that cannot come. */
static void test_a_server_that_ends_rejects_the_request(void) {
    fsh_reset();
    fsh_file_set("/file", "x", 1);
    int fd = libc_open("/file", O_RDONLY);
    CHECK(fd >= 3, "the open completes");
    fsh_end_on_request();
    CHECK(libc_close(fd) == WASMOS_PEER_GONE, "the close is PEER_GONE");
    CHECK(g_fsh_requests == 2, "the close reached fs-manager");
    CHECK(g_host_stalls == 0, "nothing waited for what could not come");
}

/* Regression: #673. An fs-manager that has already ended is reported as gone,
 * and nothing reaches it. */
static void test_a_server_already_gone_is_peer_gone(void) {
    fsh_reset();
    fsh_end();
    CHECK(libc_close(3) == WASMOS_PEER_GONE, "the close is PEER_GONE");
    CHECK(g_fsh_requests == 0, "nothing reached fs-manager");
    CHECK(g_host_stalls == 0, "nothing waited for what could not come");
}

/* Regression: #673. The completion that comes while the caller waits settles
 * the call, and the caller waits by parking on its loop's select set. */
static void test_the_call_waits_on_its_loop(void) {
    fsh_reset();
    fsh_file_set("/file", "x", 1);
    const int parks = g_host_parks;
    int fd = libc_open("/file", O_RDONLY);
    CHECK(fd >= 3, "the open completes");
    CHECK(g_host_parks > parks, "the call parked on its loop");
    CHECK(libc_close(fd) == 0, "the close completes");
    CHECK(g_fsh_yields == 0, "nothing was yielded for");
}

/* A read larger than one request moves (WASMOS_SYS_FS_IO_MAX) runs one
 * request per chunk and returns the bytes of every chunk. */
static void test_a_read_runs_one_request_per_chunk(void) {
    static uint8_t content[WASMOS_SYS_FS_IO_MAX + 4096u];
    static uint8_t got[sizeof(content)];
    for (uint32_t i = 0; i < sizeof(content); ++i) {
        content[i] = (uint8_t)(i * 13u + (i >> 12));
    }
    fsh_reset();
    fsh_file_set("/big", content, sizeof(content));
    int fd = libc_open("/big", O_RDONLY);
    CHECK(fd >= 3, "the open completes");
    CHECK(libc_read(fd, got, sizeof(got)) == (ssize_t)sizeof(got), "the read returns every byte");
    CHECK(memcmp(got, content, sizeof(content)) == 0, "the bytes are the file's");
    CHECK(g_fsh_served[FS_IPC_READ_REQ - FS_IPC_OPEN_REQ] == 2, "two requests moved them");
    CHECK(libc_close(fd) == 0, "the close completes");
}

/* The packed code a request completes with is what the call returns. */
static void test_an_error_completion_names_its_code(void) {
    fsh_reset();
    CHECK(libc_open("/missing", O_RDONLY) == WASMOS_ERR_FS_NOT_FOUND,
          "a missing file is NOT_FOUND");
    fsh_fail_next(WASMOS_ERR_FS_IO);
    CHECK(libc_close(3) == WASMOS_ERR_FS_IO, "an I/O failure is IO");
}

/* BUSY is final: the request is submitted once and the call fails with it. */
static void test_busy_is_final(void) {
    fsh_reset();
    fsh_fail_next(WASMOS_ERR_FS_BUSY);
    CHECK(libc_close(3) == WASMOS_ERR_FS_BUSY, "the close is BUSY");
    CHECK(g_fsh_requests == 1, "submitted once");
    CHECK(g_fsh_yields == 0, "nothing was yielded for");
}

/* Regression: #817. fs-manager ends between two calls: the next call is
 * WASMOS_PEER_GONE, not WASMOS_ERR_FS_BACKEND_IPC, and reaches nothing. */
static void test_a_server_that_ends_between_calls_is_peer_gone(void) {
    fsh_reset();
    fsh_file_set("/file", "x", 1);
    int fd = libc_open("/file", O_RDONLY);
    CHECK(fd >= 3, "the open completes");
    fsh_end();
    CHECK(libc_close(fd) == WASMOS_PEER_GONE, "the close is PEER_GONE");
    CHECK(g_fsh_requests == 1, "only the open reached fs-manager");
}

/* Regression: #817. fs-manager ends as it accepts libc's channel, with the
 * first request waiting behind the open: the call is WASMOS_PEER_GONE. */
static void test_a_server_that_ends_as_the_channel_opens_is_peer_gone(void) {
    fsh_reset();
    fsh_end_on_channel();
    CHECK(libc_close(3) == WASMOS_PEER_GONE, "the close is PEER_GONE");
    CHECK(g_fsh_opens == 1, "fs-manager saw the channel");
    CHECK(g_host_stalls == 0, "nothing waited for what could not come");
}

/* Regression: #817. After fs-manager ended, a later call is WASMOS_PEER_GONE
 * and reaches nothing; once fs-manager is registered again, a call reaches the
 * new one over a new channel. */
static void test_a_call_after_the_server_ended(void) {
    fsh_reset();
    fsh_file_set("/file", "x", 1);
    fsh_end_on_request();
    CHECK(libc_close(3) == WASMOS_PEER_GONE, "the outstanding close is PEER_GONE");
    CHECK(libc_close(3) == WASMOS_PEER_GONE, "a later close is PEER_GONE");
    CHECK(g_fsh_requests == 1, "the later close reached nothing");
    fsh_restart();
    int fd = libc_open("/file", O_RDONLY);
    CHECK(fd >= 3, "the open reaches the restarted fs-manager");
    CHECK(g_fsh_opens == 2, "over a new channel");
    CHECK(g_fsh_requests == 2, "the open reached it");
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
    printf("test_libc_fs\n");
    failed += RUN(test_a_server_that_ends_rejects_the_request);
    failed += RUN(test_a_server_already_gone_is_peer_gone);
    failed += RUN(test_the_call_waits_on_its_loop);
    failed += RUN(test_a_read_runs_one_request_per_chunk);
    failed += RUN(test_an_error_completion_names_its_code);
    failed += RUN(test_busy_is_final);
    failed += RUN(test_a_server_that_ends_between_calls_is_peer_gone);
    failed += RUN(test_a_server_that_ends_as_the_channel_opens_is_peer_gone);
    failed += RUN(test_a_call_after_the_server_ended);
    printf("test_libc_fs: %s\n", failed ? "FAILED" : "ok");
    return failed ? 1 : 0;
}
