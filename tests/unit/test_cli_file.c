/* test_cli_file.c - the shell's filesystem jobs and PATH lookup
 * (src/services/cli/cli_file.c) against a stub fs-manager over the simulated
 * kernel of chan_sim.c (stub: fs_chan_host.c).
 *
 * The jobs run on a loop of the process bound as the shell's (cli_file_bind),
 * and their requests ride that loop's fs channel to the stub
 * (docs/architecture/33-completion-ports.md, "First User: fs-manager"); they
 * settle only through polls of the loop. The stub serves stream files whose
 * READs wait for typed input (as /dev/tty's do), can end, and can be
 * registered again at a new endpoint. The shell's own cd/ls/readlink commands
 * (cli_file_fs_command) ride the same channel. Each case runs in a child
 * process, because the loop's fs channel lives as long as the process does.
 *
 * Regression: #817 -- the shell resolved fs-manager's endpoint once and kept
 * it, so after fs-manager restarted at a new endpoint every job went to the
 * dead one, and a job whose fs-manager had already ended failed with
 * WASMOS_ERR_FS_BACKEND_IPC instead of WASMOS_PEER_GONE. A job resolves the
 * endpoint and awaits it when it starts: one started after fs-manager ended
 * is WASMOS_PEER_GONE, one outstanding when it ends rejects with
 * WASMOS_PEER_GONE, and one started after a restart opens a channel to the
 * new endpoint. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>

#include "cli_file.h"
#include "fs_chan_host.h"
#include "wasmos_driver_abi.h"

/* The host's, which WASMOS libc's <unistd.h> does not declare. */
int fork(void);
void _exit(int status) __attribute__((noreturn));

static int g_failures;
static int g_checks;

/* The loop's fs channel lives as long as its process and has no teardown. */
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

/* Turns of the shell's main loop a run takes: enough for any exchange here
 * to settle, and for a job that waits to show it reports nothing. */
#define RUN_ROUNDS 200

/* Requests the stub completed with status 0, per FS_IPC_* opcode. */
#define SERVED(op) g_fsh_served[(op) - FS_IPC_OPEN_REQ]

/* --------------------------------------------------------- the shell's side */

static wasmos_sys_event_loop_t g_loop;
static int32_t g_shell_ep;

/* What a job reported. */
static struct {
    int opened;
    int32_t open_status;
    int reads;
    int32_t last_read;
    char text[4096];
    uint32_t text_len;
    int closed;
    int read_on; /* ask for the next chunk after each one, to the end */
} g_seen;

static void seen_opened(cli_file_job_t* job, int32_t status) {
    g_seen.opened++;
    g_seen.open_status = status;
    if (status == 0 && g_seen.read_on) {
        (void)cli_file_read(job);
    }
}

static void seen_read(cli_file_job_t* job, int32_t len) {
    g_seen.reads++;
    g_seen.last_read = len;
    if (len > 0) {
        if (g_seen.text_len + (uint32_t)len < sizeof(g_seen.text)) {
            memcpy(g_seen.text + g_seen.text_len, job->chunk, (size_t)len);
            g_seen.text_len += (uint32_t)len;
            g_seen.text[g_seen.text_len] = '\0';
        }
        if (g_seen.read_on) {
            (void)cli_file_read(job);
        }
    }
}

static void seen_closed(cli_file_job_t* job) {
    (void)job;
    g_seen.closed++;
}

static const cli_file_ops_t k_ops = {
    .opened = seen_opened,
    .read = seen_read,
    .closed = seen_closed,
};

static cli_file_job_t g_job;

/* A fresh stub fs-manager and the shell's loop over a receiver endpoint of
 * the process, bound as the shell's. */
static void shell_reset(void) {
    fsh_reset();
    memset(&g_seen, 0, sizeof(g_seen));
    memset(&g_job, 0, sizeof(g_job));
    g_shell_ep = wasmos_ipc_create_endpoint();
    wasmos_sys_event_loop_init(&g_loop, g_shell_ep, 0xC000);
    cli_file_bind(&g_loop, g_shell_ep);
}

/* The shell's main loop, briefly: report what settled, else turn the loop. */
static void run_job(cli_file_job_t* job) {
    for (int i = 0; i < RUN_ROUNDS; ++i) {
        if (!cli_file_step(job)) {
            (void)wasmos_sys_event_loop_poll(&g_loop, 4);
        }
    }
}

/* Open `path` and run the job; the open's outcome, from either the call or
 * ops->opened, and 1 when neither reported one. */
static int32_t open_and_run(const char* path) {
    const int32_t rc = cli_file_open(&g_job, path, &k_ops, 0);
    if (rc != 0) {
        return rc;
    }
    run_job(&g_job);
    return g_seen.opened ? g_seen.open_status : 1;
}

/* Whether the simulated kernel holds an await of `awaited` by `waiter`
 * (ipc_peer_await): `waiter` hears of `awaited`'s end. */
static int awaits(int32_t waiter, uint32_t awaited) {
    for (int i = 0; i < g_sim.nawaits; ++i) {
        if (g_sim.awaits[i].waiter == (uint32_t)waiter && g_sim.awaits[i].awaited == awaited) {
            return 1;
        }
    }
    return 0;
}

/* ---------------------------------------------------------------- cases */

/* A file is read a chunk per request, in order, to its end, and closed. */
static void test_a_file_is_read_to_its_end(void) {
    static char text[2500];
    shell_reset();
    memset(text, 'a', sizeof(text) - 1);
    text[sizeof(text) - 1] = '\0';
    text[1500] = 'b';
    fsh_file_set("/f.rc", text, (uint32_t)(sizeof(text) - 1u));
    g_seen.read_on = 1;
    CHECK(open_and_run("/f.rc") == 0, "the open completes");
    CHECK(g_seen.reads == 4, "three chunks and the end");
    CHECK(g_seen.last_read == 0, "the last read is the end");
    CHECK(g_seen.text_len == sizeof(text) - 1u && strcmp(g_seen.text, text) == 0,
          "the chunks are the file, in order");
    cli_file_close(&g_job);
    run_job(&g_job);
    CHECK(g_seen.closed == 1, "the close is reported");
    CHECK(SERVED(FS_IPC_CLOSE_REQ) == 1, "fs-manager closed the file");
    CHECK(g_job.stage == CLI_FILE_IDLE, "the job is idle");
    CHECK(g_fsh_plain_sends == 0, "nothing went as plain IPC");
}

/* An open fs-manager refuses reports its code and leaves the job idle. */
static void test_an_open_that_fails_reports_its_code(void) {
    shell_reset();
    fsh_file_set("/locked", "x", 1);
    fsh_fail_next(WASMOS_ERR_FS_IO);
    CHECK(open_and_run("/locked") == WASMOS_ERR_FS_IO, "the open reports IO");
    CHECK(g_job.stage == CLI_FILE_IDLE, "the job is idle");
    memset(&g_seen, 0, sizeof(g_seen));
    CHECK(open_and_run("/absent") == WASMOS_ERR_FS_NOT_FOUND, "an absent file is NOT_FOUND");
    CHECK(g_seen.opened == 1 && g_seen.reads == 0 && g_seen.closed == 0,
          "only the open is reported");
    CHECK(g_fsh_plain_sends == 0, "nothing went as plain IPC");
}

/* Each chunk of a stream is reported when it arrives, before the stream ends:
 * a read waits for input, and the job reports nothing until it comes. */
static void test_a_stream_reports_each_chunk_as_it_arrives(void) {
    shell_reset();
    fsh_file_stream("/dev/tty");
    CHECK(open_and_run("/dev/tty") == 0, "the stream opens");
    CHECK(cli_file_read(&g_job) == 0, "the read starts");
    run_job(&g_job);
    CHECK(g_seen.reads == 0 && g_job.stage == CLI_FILE_READING, "the read waits for input");
    fsh_type("/dev/tty", "echo one\n", 9);
    run_job(&g_job);
    CHECK(g_seen.reads == 1 && strcmp(g_seen.text, "echo one\n") == 0, "the first line arrives");
    CHECK(cli_file_read(&g_job) == 0, "the next read starts");
    run_job(&g_job);
    CHECK(g_seen.reads == 1, "the next read waits");
    fsh_type("/dev/tty", "echo two\n", 9);
    run_job(&g_job);
    CHECK(g_seen.reads == 2 && strcmp(g_seen.text, "echo one\necho two\n") == 0,
          "the second line arrives");
    CHECK(g_fsh_plain_sends == 0, "nothing went as plain IPC");
}

/* A close does not wait for a read that waits for input: it is sent at once,
 * the read's answer is discarded, and the job ends idle and takes the next
 * open. */
static void test_a_close_overtakes_a_waiting_read(void) {
    shell_reset();
    fsh_file_stream("/dev/tty");
    CHECK(open_and_run("/dev/tty") == 0, "the stream opens");
    CHECK(cli_file_read(&g_job) == 0, "the read starts");
    run_job(&g_job);
    cli_file_close(&g_job);
    run_job(&g_job);
    CHECK(SERVED(FS_IPC_CLOSE_REQ) == 1, "fs-manager closed the stream");
    CHECK(g_seen.closed == 1, "the close is reported");
    CHECK(g_seen.reads == 0, "the overtaken read is not");
    CHECK(g_job.stage == CLI_FILE_IDLE && !g_job.future && !g_job.close_future,
          "the job is idle with nothing in flight");
    memset(&g_seen, 0, sizeof(g_seen));
    CHECK(open_and_run("/dev/tty") == 0, "the job opens again");
    CHECK(g_fsh_plain_sends == 0, "nothing went as plain IPC");
}

/* A close asked for while the open is in flight closes the file once it
 * opens, and reports only closed. */
static void test_a_close_during_the_open_closes_what_opens(void) {
    shell_reset();
    fsh_file_set("/f.rc", "x\n", 2);
    CHECK(cli_file_open(&g_job, "/f.rc", &k_ops, 0) == 0, "the open starts");
    cli_file_close(&g_job);
    run_job(&g_job);
    CHECK(g_seen.opened == 0, "the open is not reported");
    CHECK(g_seen.closed == 1, "the close is");
    CHECK(SERVED(FS_IPC_OPEN_REQ) == 1 && SERVED(FS_IPC_CLOSE_REQ) == 1,
          "fs-manager opened and closed the file");
    CHECK(g_job.stage == CLI_FILE_IDLE, "the job is idle");
    CHECK(g_fsh_plain_sends == 0, "nothing went as plain IPC");
}

/* Regression: #817. fs-manager's end while a read waits rejects the read with
 * WASMOS_PEER_GONE: its hangup reaches the shell's loop, and the loop's fs
 * channel fails what it carries. */
static void test_a_hangup_rejects_the_waiting_read(void) {
    shell_reset();
    fsh_file_stream("/dev/tty");
    CHECK(open_and_run("/dev/tty") == 0, "the stream opens");
    CHECK(cli_file_read(&g_job) == 0, "the read starts");
    run_job(&g_job);
    CHECK(g_seen.reads == 0, "the read waits");
    fsh_end();
    run_job(&g_job);
    CHECK(g_seen.reads == 1, "the read is reported once");
    CHECK(g_seen.last_read == WASMOS_PEER_GONE, "as PEER_GONE");
    CHECK(g_job.stage == CLI_FILE_OPEN, "the job stays open for its close");
    CHECK(g_fsh_plain_sends == 0, "nothing went as plain IPC");
}

/* What one of the shell's own commands ended with, as cli_file_fs_command's
 * callback saw it. */
static struct {
    int calls;
    int32_t status;
    wasmos_ipc_message_t reply;
} g_dir_reply;

static void on_dir_done(void* user, wasmos_sys_wasm_fs_request_t* request, int32_t status) {
    (void)user;
    g_dir_reply.calls++;
    g_dir_reply.status = status;
    g_dir_reply.reply = request->reply;
}

/* Regression: #798. fs-manager ends while a cd or ls of the shell's own is in
 * flight: the command's answer cannot come, so it completes with
 * WASMOS_PEER_GONE, once, and the shell's prompt can return. The second
 * command goes to fs-manager registered again. */
static void test_a_hangup_completes_a_shell_command_in_flight(void) {
    static const uint32_t kinds[] = {FS_IPC_CHDIR_REQ, FS_IPC_READDIR_REQ};
    static wasmos_sys_wasm_fs_request_t req;
    static char result[256];
    const wasmos_fs_readdir_req_t list = {.cursor = 0, .path_len = 0};
    shell_reset();
    for (int k = 0; k < 2; ++k) {
        if (k > 0) {
            fsh_restart();
        }
        memset(&g_dir_reply, 0, sizeof(g_dir_reply));
        const int requests = g_fsh_requests;
        fsh_end_on_request();
        CHECK(cli_file_fs_command(&req,
                                  kinds[k],
                                  kinds[k] == FS_IPC_CHDIR_REQ ? "/apps" : NULL,
                                  &list,
                                  (uint32_t)sizeof(list),
                                  result,
                                  (uint32_t)sizeof(result),
                                  on_dir_done,
                                  0) == 0,
              "the command is sent");
        CHECK(g_dir_reply.calls == 0, "its callback does not run inside the send");
        run_job(&g_job);
        CHECK(g_fsh_requests == requests + 1, "the current fs-manager received it");
        CHECK(g_dir_reply.calls == 1, "the command completes once");
        CHECK(g_dir_reply.status == WASMOS_PEER_GONE, "with PEER_GONE");
        CHECK(req.state == WASMOS_SYS_FS_REQUEST_IDLE, "and its record is idle again");
    }
    CHECK(g_fsh_plain_sends == 0, "nothing went as plain IPC");
}

/* A shell command is answered over the channel: a listing chunk lands in the
 * command's result buffer with the reply words, though fs-manager's message
 * queue is full (the stub refuses every plain-IPC send WASMOS_FULL). */
static void test_a_shell_command_rides_the_channel(void) {
    static wasmos_sys_wasm_fs_request_t req;
    static char result[256];
    const wasmos_fs_readdir_req_t list = {.cursor = 0, .path_len = 0};
    shell_reset();
    fsh_file_set("motd", "hi", 2);
    fsh_file_set("notes", "x", 1);
    memset(&g_dir_reply, 0, sizeof(g_dir_reply));
    CHECK(cli_file_fs_command(&req,
                              FS_IPC_READDIR_REQ,
                              NULL,
                              &list,
                              (uint32_t)sizeof(list),
                              result,
                              (uint32_t)sizeof(result),
                              on_dir_done,
                              0) == 0,
          "the listing is asked for");
    run_job(&g_job);
    CHECK(g_dir_reply.calls == 1 && g_dir_reply.status == 0, "it completes once, with 0");
    CHECK(g_dir_reply.reply.arg1 == (int32_t)strlen("motd\nnotes\n") &&
              g_dir_reply.reply.arg2 == 2 && g_dir_reply.reply.arg3 == 0,
          "its words: the chunk's bytes, its two entries, no next cursor");
    CHECK(memcmp(result, "motd\nnotes\n", strlen("motd\nnotes\n")) == 0,
          "the lines land in the command's buffer");
    CHECK(g_fsh_plain_sends == 0, "nothing went as plain IPC");
}

/* A hangup of another endpoint changes nothing: a read waiting on fs-manager
 * keeps waiting and completes with fs-manager's answer. */
static void test_a_hangup_of_another_peer_is_ignored(void) {
    shell_reset();
    fsh_file_stream("/dev/tty");
    CHECK(open_and_run("/dev/tty") == 0, "the stream opens");
    CHECK(cli_file_read(&g_job) == 0, "the read starts");
    run_job(&g_job);
    /* Another party the shell awaits ends: the kernel posts its hangup to
     * the shell's receiver. */
    const uint32_t other_ctx = 9u;
    const uint32_t other = sim_ep_create(&g_sim, other_ctx, 0);
    CHECK(wasmos_ipc_peer_await(g_shell_ep, (int32_t)other) == 0, "the shell awaits the other");
    sim_kill(&g_sim, other_ctx);
    run_job(&g_job);
    CHECK(g_seen.reads == 0 && g_job.stage == CLI_FILE_READING, "the read still waits");
    fsh_type("/dev/tty", "ls\n", 3);
    run_job(&g_job);
    CHECK(g_seen.reads == 1 && strcmp(g_seen.text, "ls\n") == 0, "and completes with the input");
    CHECK(g_fsh_plain_sends == 0, "nothing went as plain IPC");
}

/* Regression: #817. A job started after fs-manager ended reports
 * WASMOS_PEER_GONE, the code a lost fs-manager has everywhere else, from the
 * call, with no op run. */
static void test_a_job_after_fs_manager_ended_is_peer_gone(void) {
    shell_reset();
    fsh_file_set("/f.rc", "x\n", 2);
    CHECK(open_and_run("/f.rc") == 0, "the first job opens");
    cli_file_close(&g_job);
    run_job(&g_job);
    fsh_end();
    memset(&g_seen, 0, sizeof(g_seen));
    CHECK(open_and_run("/f.rc") == WASMOS_PEER_GONE, "the next job is PEER_GONE");
    CHECK(g_seen.opened == 0, "no op ran");
    CHECK(g_job.stage == CLI_FILE_IDLE, "the job is idle");
    CHECK(g_fsh_plain_sends == 0, "nothing went as plain IPC");
}

/* Regression: #817. A job goes to the fs-manager registered when it starts: a
 * restarted fs-manager at a new endpoint serves the next job over a new
 * channel, and the shell awaits it. */
static void test_a_job_goes_to_the_current_fs_manager(void) {
    shell_reset();
    fsh_file_set("/f.rc", "x\n", 2);
    const uint32_t first = fsh_endpoint();
    CHECK(open_and_run("/f.rc") == 0, "the first job opens");
    CHECK(g_job.fs_endpoint == (int32_t)first, "at the first fs-manager");
    cli_file_close(&g_job);
    run_job(&g_job);
    fsh_restart();
    const uint32_t second = fsh_endpoint();
    CHECK(second != first, "fs-manager is registered at a new endpoint");
    memset(&g_seen, 0, sizeof(g_seen));
    g_seen.read_on = 1;
    CHECK(open_and_run("/f.rc") == 0, "the next job opens");
    CHECK(g_job.fs_endpoint == (int32_t)second, "at the restarted fs-manager");
    CHECK(strcmp(g_seen.text, "x\n") == 0 && g_seen.last_read == 0, "and reads the file there");
    CHECK(g_fsh_opens == 2, "over a second channel");
    CHECK(awaits(g_shell_ep, second), "the shell awaits the restarted fs-manager");
    CHECK(g_fsh_plain_sends == 0, "nothing went as plain IPC");
}

/* --- PATH lookup --- */

static cli_lookup_t g_lookup;
static struct {
    int done;
    int32_t status;
    char path[96];
} g_found;

static void lookup_done(void* user, int32_t status, const char* path) {
    (void)user;
    g_found.done++;
    g_found.status = status;
    snprintf(g_found.path, sizeof(g_found.path), "%s", path ? path : "");
}

static void lookup_reset(void) {
    shell_reset();
    memset(&g_lookup, 0, sizeof(g_lookup));
    memset(&g_found, 0, sizeof(g_found));
}

/* The shell's main loop, briefly, over the lookup. */
static void run_lookup(void) {
    for (int i = 0; i < RUN_ROUNDS; ++i) {
        if (!cli_lookup_step(&g_lookup)) {
            (void)wasmos_sys_event_loop_poll(&g_loop, 4);
        }
    }
}

/* The first $PATH directory holding the name is the answer; the candidate it
 * opened is closed before it is reported, and `done` never runs from begin. */
static void test_the_lookup_finds_the_first_path_directory_holding_it(void) {
    lookup_reset();
    fsh_file_set("/b/tool", "", 0);
    fsh_file_set("/c/tool", "", 0);
    CHECK(cli_lookup_begin(&g_lookup, "tool", "/a:/b/:/c", "/home", lookup_done, 0) == 0,
          "the lookup starts");
    CHECK(g_found.done == 0, "done does not run from begin");
    run_lookup();
    CHECK(g_found.done == 1 && g_found.status == 0, "the lookup finds it");
    CHECK(strcmp(g_found.path, "/b/tool") == 0, "in the first directory holding it");
    CHECK(g_fsh_requests == 3, "two probes and a close");
    CHECK(SERVED(FS_IPC_OPEN_REQ) == 1 && SERVED(FS_IPC_CLOSE_REQ) == 1,
          "the candidate that opened is closed");
    CHECK(!g_lookup.active, "the lookup ends");
    CHECK(g_fsh_plain_sends == 0, "nothing went as plain IPC");
}

/* After $PATH the working directory is probed. */
static void test_the_lookup_falls_back_to_the_working_directory(void) {
    lookup_reset();
    fsh_file_set("/home/tool", "", 0);
    CHECK(cli_lookup_begin(&g_lookup, "tool", "/a", "/home", lookup_done, 0) == 0,
          "the lookup starts");
    run_lookup();
    CHECK(g_found.done == 1 && g_found.status == 0, "the lookup finds it");
    CHECK(strcmp(g_found.path, "/home/tool") == 0, "in the working directory");
    CHECK(g_fsh_plain_sends == 0, "nothing went as plain IPC");
}

/* A name found nowhere is WASMOS_ERR_FS_NOT_FOUND. A probe that fails for
 * any other reason than the file being absent ends the lookup with that
 * reason (Regression: #817): going on to the next directory could run a
 * same-named program the failed directory shadows. */
static void test_the_lookup_stops_at_the_first_hard_reason(void) {
    lookup_reset();
    CHECK(cli_lookup_begin(&g_lookup, "tool", "/a:/b", "/", lookup_done, 0) == 0,
          "the first lookup starts");
    run_lookup();
    CHECK(g_found.done == 1 && g_found.status == WASMOS_ERR_FS_NOT_FOUND,
          "a name found nowhere is NOT_FOUND");
    CHECK(g_fsh_requests == 3, "after both directories and the working directory");

    memset(&g_found, 0, sizeof(g_found));
    fsh_file_fail_open("/b/other", WASMOS_ERR_FS_IO);
    fsh_file_fail_open("/c/other", WASMOS_ERR_FS_NO_FD);
    const int requests = g_fsh_requests;
    CHECK(cli_lookup_begin(&g_lookup, "other", "/a:/b:/c", "/", lookup_done, 0) == 0,
          "the second lookup starts");
    run_lookup();
    CHECK(g_found.done == 1 && g_found.status == WASMOS_ERR_FS_IO,
          "the first hard reason ends the lookup");
    CHECK(g_fsh_requests == requests + 2, "no directory after it is probed");
    CHECK(g_fsh_plain_sends == 0, "nothing went as plain IPC");
}

/* Regression: #817. A lookup after fs-manager ended names that: its reason is
 * WASMOS_PEER_GONE, not WASMOS_ERR_FS_BACKEND_IPC. */
static void test_the_lookup_reports_a_lost_fs_manager(void) {
    lookup_reset();
    fsh_end();
    CHECK(cli_lookup_begin(&g_lookup, "tool", "/a", "/", lookup_done, 0) == 0, "the lookup starts");
    run_lookup();
    CHECK(g_found.done == 1 && g_found.status == WASMOS_PEER_GONE, "it reports PEER_GONE");
    CHECK(g_fsh_plain_sends == 0, "nothing went as plain IPC");
}

/* A second lookup while one is active is refused. */
static void test_one_lookup_at_a_time(void) {
    lookup_reset();
    CHECK(cli_lookup_begin(&g_lookup, "tool", "/a", "/", lookup_done, 0) == 0,
          "the first lookup starts");
    CHECK(cli_lookup_begin(&g_lookup, "other", "/a", "/", lookup_done, 0) == WASMOS_AGAIN,
          "a second is refused");
    run_lookup();
    CHECK(g_found.done == 1, "the first ends once");
    CHECK(g_fsh_plain_sends == 0, "nothing went as plain IPC");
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
    printf("test_cli_file\n");
    failed += RUN(test_a_file_is_read_to_its_end);
    failed += RUN(test_an_open_that_fails_reports_its_code);
    failed += RUN(test_a_stream_reports_each_chunk_as_it_arrives);
    failed += RUN(test_a_close_overtakes_a_waiting_read);
    failed += RUN(test_a_close_during_the_open_closes_what_opens);
    failed += RUN(test_a_hangup_rejects_the_waiting_read);
    failed += RUN(test_a_hangup_completes_a_shell_command_in_flight);
    failed += RUN(test_a_shell_command_rides_the_channel);
    failed += RUN(test_a_hangup_of_another_peer_is_ignored);
    failed += RUN(test_a_job_after_fs_manager_ended_is_peer_gone);
    failed += RUN(test_a_job_goes_to_the_current_fs_manager);
    failed += RUN(test_the_lookup_finds_the_first_path_directory_holding_it);
    failed += RUN(test_the_lookup_falls_back_to_the_working_directory);
    failed += RUN(test_the_lookup_stops_at_the_first_hard_reason);
    failed += RUN(test_the_lookup_reports_a_lost_fs_manager);
    failed += RUN(test_one_lookup_at_a_time);
    printf("test_cli_file: %s\n", failed ? "FAILED" : "ok");
    return failed ? 1 : 0;
}
