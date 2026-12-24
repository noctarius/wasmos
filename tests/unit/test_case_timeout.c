/* test_case_timeout.c - the per-case watchdog of test_shuffle.h.
 *
 * The host unit gate exists to catch run-queue and wait-list defects, and the
 * most likely symptom of one -- a corrupted list walked forever, a lost wake
 * that leaves a joiner blocked -- is a case that never returns. A case that
 * never returns must end the suite with its own name printed, not stall the
 * gate.
 *
 * Every scenario runs a miniature suite in a child process -- this binary,
 * re-executed as `--child <suite>` with WASMOS_TEST_CASE_TIMEOUT=1 and its stdout
 * on a pipe -- and the parent judges the child from outside: how it ended,
 * within how long, and what it printed. The parent bounds its own wait
 * (k_parent_patience_ms) and kills a child still running past it, so a watchdog
 * that never fires reports as a failure instead of hanging this suite as well.
 *
 * The child is exec'd rather than only forked: in the TSan build the parent
 * already runs test_shuffle.h's watchdog thread, and TSan refuses to start
 * threads in a forked child of a threaded process, which the lost-wake suite
 * and the child's own watchdog both need.
 *
 * Each case returns 0 to pass or __LINE__ to fail (test_shuffle.h). */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "test_shuffle.h"

extern char** environ;

/* The bounds the children run under. A hanging scenario needs the shortest
 * bound the watchdog has; the per-case check needs cases that fit their bound
 * with room for a loaded runner's oversleep, and together exceed it. */
static char k_hang_bound[] = "WASMOS_TEST_CASE_TIMEOUT=1";
static char k_finite_bound[] = "WASMOS_TEST_CASE_TIMEOUT=2";
#define FINITE_CASE_MS 1200

/* Exit status of a suite the watchdog stopped (test_shuffle.h). */
#define TIMEOUT_EXIT_STATUS 124

/* How long the parent waits for a child whose cases are bounded at 1 s. The
 * margin covers fork, the seed line and a loaded CI runner; a watchdog that
 * works ends the child within about a second. */
static const long k_parent_patience_ms = 15000;

typedef struct {
    int finished;    /* 1 when the child ended on its own, 0 when it was killed. */
    int exited;      /* WIFEXITED */
    int exit_status; /* WEXITSTATUS when exited */
    long elapsed_ms; /* fork to reap */
    char output[4096];
} child_result_t;

static long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static void sleep_ms(long ms) {
    struct timespec ts = {ms / 1000L, (ms % 1000L) * 1000000L};
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

/* Drain whatever the child wrote so far into result->output. The read end is
 * non-blocking; EOF or EAGAIN ends the drain. */
static void drain(int fd, child_result_t* result, size_t* used) {
    for (;;) {
        size_t room = sizeof(result->output) - 1u - *used;
        if (room == 0) {
            return;
        }
        ssize_t n = read(fd, result->output + *used, room);
        if (n <= 0) {
            return;
        }
        *used += (size_t)n;
        result->output[*used] = '\0';
    }
}

/* argv[0], the binary the children re-execute. */
static const char* g_self;

/* The environment for a child: this process's, with WASMOS_TEST_CASE_TIMEOUT
 * replaced by `timeout_entry` (a "WASMOS_TEST_CASE_TIMEOUT=<s>" literal). Built
 * in the parent, so this suite's own cases keep the default bound. Owned by the
 * caller; free the array, not its strings. */
static char** child_environment(char* timeout_entry) {
    const char* prefix = "WASMOS_TEST_CASE_TIMEOUT=";
    size_t count = 0;
    while (environ[count]) {
        ++count;
    }
    char** env = calloc(count + 2u, sizeof(*env));
    if (!env) {
        return 0;
    }
    size_t used = 0;
    for (size_t i = 0; i < count; ++i) {
        if (strncmp(environ[i], prefix, strlen(prefix)) != 0) {
            env[used++] = environ[i];
        }
    }
    env[used++] = timeout_entry;
    env[used] = 0;
    return env;
}

/* Run the miniature suite `suite` in a child (`g_self --child <suite>`) with its
 * cases bounded by `timeout_entry` and its stdout on a pipe; fill `result` with
 * how it ended. Returns -1 when the child could not be started. */
static int run_child(const char* suite, char* timeout_entry, child_result_t* result) {
    int fds[2];
    size_t used = 0;

    memset(result, 0, sizeof(*result));
    char** env = child_environment(timeout_entry);
    if (!env) {
        return -1;
    }
    if (pipe(fds) != 0) {
        free(env);
        return -1;
    }
    fflush(stdout);
    long start = now_ms();
    pid_t pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        free(env);
        return -1;
    }
    if (pid == 0) {
        /* Only async-signal-safe calls between fork and exec. */
        char* argv[] = {(char*)g_self, "--child", (char*)suite, 0};
        close(fds[0]);
        dup2(fds[1], 1);
        close(fds[1]);
        execve(g_self, argv, env);
        _exit(127);
    }
    free(env);
    close(fds[1]);
    fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL) | O_NONBLOCK);

    int status = 0;
    for (;;) {
        drain(fds[0], result, &used);
        pid_t done = waitpid(pid, &status, WNOHANG);
        if (done == pid) {
            result->finished = 1;
            break;
        }
        if (now_ms() - start > k_parent_patience_ms) {
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
            break;
        }
        sleep_ms(20);
    }
    result->elapsed_ms = now_ms() - start;
    drain(fds[0], result, &used);
    close(fds[0]);
    result->exited = WIFEXITED(status);
    result->exit_status = result->exited ? WEXITSTATUS(status) : -1;
    return 0;
}

/* Report the child's verdict for a failed check and return `marker`, so a red
 * run says what the watchdog did. A passing check prints nothing: the child's
 * TIMEOUT lines are expected here and would mislead a reader scanning a log. */
static int fail(const char* scenario, const child_result_t* r, int marker) {
    printf("  %s: %s after %ld ms, exit %d, output:\n%s\n",
           scenario,
           r->finished ? "ended" : "was still running and was killed",
           r->elapsed_ms,
           r->exit_status,
           r->output);
    return marker;
}

/* ---- miniature suites run inside the child ---- */

static int case_passes(void) {
    return 0;
}

static int case_spins_forever(void) {
    volatile unsigned long spins = 0;
    for (;;) {
        ++spins;
    }
    return 0;
}

static void void_case_passes(void) {}

static pthread_mutex_t g_never_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_never_cond = PTHREAD_COND_INITIALIZER;

/* Waits on a condition variable nothing ever signals: a lost wake. */
static void* waiter_never_woken(void* arg) {
    (void)arg;
    pthread_mutex_lock(&g_never_lock);
    for (;;) {
        pthread_cond_wait(&g_never_cond, &g_never_lock);
    }
    return 0;
}

/* Joins a thread that never finishes, so the main thread sits blocked in
 * pthread_join -- the shape of a lost wake in the SMP suites. */
static void void_case_joins_a_lost_waiter(void) {
    pthread_t waiter;
    if (pthread_create(&waiter, 0, waiter_never_woken, 0) == 0) {
        pthread_join(waiter, 0);
    }
}

static int case_takes_finite_time(void) {
    sleep_ms(FINITE_CASE_MS);
    return 0;
}

static int suite_with_spinning_case(void) {
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(case_passes),
        WASMOS_TEST_CASE(case_spins_forever),
    };
    return wasmos_test_run_all(cases, 2);
}

static int suite_with_lost_wake(void) {
    static const wasmos_test_void_case_t cases[] = {
        WASMOS_TEST_CASE(void_case_passes),
        WASMOS_TEST_CASE(void_case_joins_a_lost_waiter),
    };
    (void)wasmos_test_run_all_void(cases, 2);
    return 0;
}

/* A suite that walks its own named table (the scheduler and IPC suites' shape)
 * and brackets each case itself. */
static int suite_with_own_runner(void) {
    static const wasmos_test_void_case_t tests[] = {
        {"own_runner_passes", void_case_passes},
        {"own_runner_joins_a_lost_waiter", void_case_joins_a_lost_waiter},
    };
    int order[WASMOS_TEST_MAX_CASES];
    (void)wasmos_test_shuffle(order, 2);
    for (int i = 0; i < 2; ++i) {
        wasmos_test_case_begin(tests[order[i]].name);
        tests[order[i]].fn();
        wasmos_test_case_end();
    }
    return 0;
}

static void void_case_prints_a_marker(void) {
    printf("marker printed before the hang\n");
}

static void void_case_spins_forever(void) {
    (void)case_spins_forever();
}

/* A case that prints, then one that hangs, in that order: what the first wrote
 * sits in stdout's buffer (a pipe here, as on CI) when the watchdog fires. */
static int suite_that_prints_then_hangs(void) {
    static const wasmos_test_void_case_t tests[] = {
        {"prints_a_marker", void_case_prints_a_marker},
        {"spins_after_printing", void_case_spins_forever},
    };
    for (int i = 0; i < 2; ++i) {
        wasmos_test_case_begin(tests[i].name);
        tests[i].fn();
        wasmos_test_case_end();
    }
    return 0;
}

/* Two cases of FINITE_CASE_MS each: together past the 2 s bound, each within it
 * with 800 ms to spare. */
static int suite_of_slow_but_finite_cases(void) {
    static const wasmos_test_case_t cases[] = {
        {"case_takes_finite_time_first", case_takes_finite_time},
        {"case_takes_finite_time_second", case_takes_finite_time},
    };
    return wasmos_test_run_all(cases, 2);
}

/* ---- the cases of this suite ---- */

/* Regression: #167 -- a case that never returns (a corrupted wait list walked
 * forever) hung the unit gate indefinitely, with no indication of which case
 * was running, instead of failing it. */
static int test_a_spinning_case_is_stopped_and_named(void) {
    child_result_t r;
    if (run_child("spinning", k_hang_bound, &r) != 0) {
        return __LINE__;
    }
    if (!r.finished) {
        return fail("spinning case", &r, __LINE__); /* the watchdog never fired */
    }
    if (!r.exited || r.exit_status != TIMEOUT_EXIT_STATUS) {
        return fail("spinning case", &r, __LINE__);
    }
    if (!strstr(r.output, "TIMEOUT case_spins_forever")) {
        return fail("spinning case", &r, __LINE__); /* stopped, but without naming the case */
    }
    if (!strstr(r.output, "WASMOS_TEST_SEED=0x")) {
        return fail(
            "spinning case", &r, __LINE__); /* the order that reached the hang must be replayable */
    }
    return 0;
}

/* Regression: #167 -- a lost wake leaves the main thread blocked in
 * pthread_join, the SMP suites' shape of the same hang; the watchdog must reach
 * a process whose every thread is blocked. */
static int test_a_case_blocked_on_a_lost_wake_is_stopped_and_named(void) {
    child_result_t r;
    if (run_child("lost-wake", k_hang_bound, &r) != 0) {
        return __LINE__;
    }
    if (!r.finished) {
        return fail("lost wake", &r, __LINE__);
    }
    if (!r.exited || r.exit_status != TIMEOUT_EXIT_STATUS) {
        return fail("lost wake", &r, __LINE__);
    }
    if (!strstr(r.output, "TIMEOUT void_case_joins_a_lost_waiter")) {
        return fail("lost wake", &r, __LINE__);
    }
    return 0;
}

/* A suite with its own runner reaches the watchdog through
 * wasmos_test_case_begin/end and gets the same report. */
static int test_a_suite_with_its_own_runner_names_its_hanging_case(void) {
    child_result_t r;
    if (run_child("own-runner", k_hang_bound, &r) != 0) {
        return __LINE__;
    }
    if (!r.finished || !r.exited || r.exit_status != TIMEOUT_EXIT_STATUS) {
        return fail("own runner", &r, __LINE__);
    }
    if (!strstr(r.output, "TIMEOUT own_runner_joins_a_lost_waiter")) {
        return fail("own runner", &r, __LINE__);
    }
    return 0;
}

/* Regression: #167 (PR #963 review) -- the watchdog ends the process with
 * _exit, which discards stdio buffers; on CI's pipe stdout is fully buffered, so
 * a [fail] line an earlier case printed vanished and only TIMEOUT remained. */
static int test_output_printed_before_a_hang_survives_the_timeout(void) {
    child_result_t r;
    if (run_child("prints-then-hangs", k_hang_bound, &r) != 0) {
        return __LINE__;
    }
    if (!r.finished || !r.exited || r.exit_status != TIMEOUT_EXIT_STATUS) {
        return fail("prints then hangs", &r, __LINE__);
    }
    if (!strstr(r.output, "TIMEOUT spins_after_printing")) {
        return fail("prints then hangs", &r, __LINE__);
    }
    if (!strstr(r.output, "marker printed before the hang")) {
        return fail("prints then hangs", &r, __LINE__);
    }
    return 0;
}

/* The bound is per case: a suite whose cases each finish within it passes
 * however long the cases take together. */
static int test_the_bound_applies_to_each_case_not_the_suite(void) {
    child_result_t r;
    if (run_child("slow-but-finite", k_finite_bound, &r) != 0) {
        return __LINE__;
    }
    if (!r.finished || !r.exited || r.exit_status != 0) {
        return fail("slow but finite cases", &r, __LINE__);
    }
    if (strstr(r.output, "TIMEOUT")) {
        return fail("slow but finite cases", &r, __LINE__);
    }
    return 0;
}

/* The miniature suites a child runs, by the name run_child passes. */
static const struct {
    const char* name;
    int (*run)(void);
} k_child_suites[] = {
    {"spinning", suite_with_spinning_case},
    {"lost-wake", suite_with_lost_wake},
    {"own-runner", suite_with_own_runner},
    {"slow-but-finite", suite_of_slow_but_finite_cases},
    {"prints-then-hangs", suite_that_prints_then_hangs},
};

int main(int argc, char** argv) {
    g_self = argv[0];
    if (argc == 3 && strcmp(argv[1], "--child") == 0) {
        for (size_t i = 0; i < sizeof(k_child_suites) / sizeof(k_child_suites[0]); ++i) {
            if (strcmp(argv[2], k_child_suites[i].name) == 0) {
                int rc = k_child_suites[i].run();
                fflush(stdout);
                return rc;
            }
        }
        printf("test_case_timeout: no child suite named %s\n", argv[2]);
        return 2;
    }

    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_a_spinning_case_is_stopped_and_named),
        WASMOS_TEST_CASE(test_a_case_blocked_on_a_lost_wake_is_stopped_and_named),
        WASMOS_TEST_CASE(test_a_suite_with_its_own_runner_names_its_hanging_case),
        WASMOS_TEST_CASE(test_output_printed_before_a_hang_survives_the_timeout),
        WASMOS_TEST_CASE(test_the_bound_applies_to_each_case_not_the_suite),
    };
    int rc = wasmos_test_run_all(cases, (int)(sizeof(cases) / sizeof(cases[0])));
    if (rc == 0) {
        printf("test_case_timeout: ok\n");
    }
    return rc;
}
