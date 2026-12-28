/* test_cli_file_chan.c - the shell's file jobs (src/services/cli/cli_file.c)
 * against an fs-manager whose message queue is full, over the simulated
 * kernel of chan_sim.c (stub: fs_chan_host.c).
 *
 * The jobs run on a loop of the process, as the shell's do on its own loop.
 * The stub fs-manager serves the fs protocol on completion channels and
 * refuses every plain-IPC send with WASMOS_FULL. Each case runs in a child
 * process, because the loop's fs channel lives as long as the process does.
 *
 * Regression: #1062 -- a job's requests went as messages into fs-manager's IPC
 * queue. A full queue refused each with WASMOS_FULL, which has no event for
 * room, so cli_file_step yielded and sent it again, up to
 * WASMOS_SYS_FS_SEND_RETRY_LIMIT times, and then reported the job failed. The
 * jobs submit to the loop's fs channel (docs/architecture/33-completion-
 * ports.md, "First User: fs-manager"), where nothing is refused: a job opens,
 * reads and closes with no plain-IPC send and no yield. */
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

/* What the job reported. */
static struct {
    int opened;
    int32_t open_status;
    int reads;
    int32_t read_len;
    int closed;
} g_job;

static void on_opened(cli_file_job_t* job, int32_t status) {
    (void)job;
    g_job.opened++;
    g_job.open_status = status;
}

static void on_read(cli_file_job_t* job, int32_t len) {
    (void)job;
    g_job.reads++;
    g_job.read_len = len;
}

static void on_closed(cli_file_job_t* job) {
    (void)job;
    g_job.closed++;
}

static const cli_file_ops_t g_ops = {on_opened, on_read, on_closed};

/* Step the job and turn the loop until `*count` moves, at most `rounds`
 * times. */
static void run_until(wasmos_sys_event_loop_t* loop, cli_file_job_t* job, const int* count,
                      int rounds) {
    const int start = *count;
    for (int i = 0; i < rounds && *count == start; ++i) {
        if (!cli_file_step(job)) {
            (void)wasmos_sys_event_loop_poll(loop, 1);
        }
    }
}

/* A job opens a script, reads it in one chunk and closes it, none of it
 * through fs-manager's full queue. */
static void test_a_job_completes(void) {
    static const char script[] = "echo one\necho two\n";
    fsh_reset();
    fsh_file_set("/script", script, (uint32_t)(sizeof(script) - 1u));
    memset(&g_job, 0, sizeof(g_job));
    wasmos_sys_event_loop_t loop;
    int32_t ep = wasmos_ipc_create_endpoint();
    wasmos_sys_event_loop_init(&loop, ep, 0x100);
    cli_file_bind(&loop, ep);
    static cli_file_job_t job;
    memset(&job, 0, sizeof(job));

    CHECK(cli_file_open(&job, "/script", &g_ops, 0) == 0, "the open starts");
    run_until(&loop, &job, &g_job.opened, 10000);
    CHECK(g_job.opened == 1 && g_job.open_status == 0, "the open completes");
    CHECK(cli_file_read(&job) == 0, "the read starts");
    run_until(&loop, &job, &g_job.reads, 10000);
    CHECK(g_job.reads == 1 && g_job.read_len == (int32_t)(sizeof(script) - 1u),
          "the read returns the script");
    CHECK(memcmp(job.chunk, script, sizeof(script) - 1u) == 0, "the bytes are the script's");
    cli_file_close(&job);
    run_until(&loop, &job, &g_job.closed, 10000);
    CHECK(g_job.closed == 1, "the close completes");
    CHECK(g_fsh_plain_sends == 0, "nothing went to fs-manager's full queue");
    CHECK(g_fsh_yields == 0, "nothing was yielded for");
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

int main(void) {
    int failed = 0;
    printf("test_cli_file_chan\n");
    failed += run_case("a_job_completes", test_a_job_completes);
    printf("test_cli_file_chan: %s\n", failed ? "FAILED" : "ok");
    return failed ? 1 : 0;
}
