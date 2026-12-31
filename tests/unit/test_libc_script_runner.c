/* Host tests for the .rc script runner (src/libc/src/script.c, contract in
 * wasmos/script.h): the step API a host uses to wait for a command without
 * blocking, and wasmos_script_run, which is now a synchronous loop over it.
 *
 * script.c is compiled for the host and reads real files, which each case
 * writes under /tmp with a fixed prefix and main() removes at the end. The hooks only record what
 * they were asked to do; a case decides whether a hook completes at once or goes pending.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wasmos/api.h"
#include "wasmos/script.h"
#include "test_shuffle.h"

/* Every script file is RC_PREFIX<name>; nested `script`/`source` lines name
 * their files the same way. g_written lists them for removal. */
#define RC_PREFIX "/tmp/wasmos_script_runner_test_"

/* Standard C, declared here because the in-tree stdio.h -- which a tool reading
 * this file with the guest include path picks up -- does not declare it. The
 * test binary links the host libc's. */
int remove(const char* path);
static const char* g_written[16];
static int g_written_n;

/* Every hook call, as "<hook>:<argument>" lines. */
static char g_log[4096];
static int g_pending_mask; /* bit per hook: 1 start, 2 spawn, 4 exec, 8 wait, 16 service */
static int g_start_rc;
static int32_t g_exec_code;

static void log_call(const char* hook, const char* arg) {
    size_t n = strlen(g_log);
    snprintf(g_log + n, sizeof(g_log) - n, "%s:%s\n", hook, arg ? arg : "");
}

static int hook_start(void* user, const char* path) {
    (void)user;
    log_call("start", path);
    return (g_pending_mask & 1) ? WASMOS_SCRIPT_HOOK_PENDING : g_start_rc;
}
static int hook_spawn(void* user, const char* path) {
    (void)user;
    log_call("spawn", path);
    return (g_pending_mask & 2) ? WASMOS_SCRIPT_HOOK_PENDING : 0;
}
static int hook_exec(void* user, const char* path, const char* args, int32_t* out) {
    (void)user;
    (void)args;
    log_call("exec", path);
    if (g_pending_mask & 4) {
        return WASMOS_SCRIPT_HOOK_PENDING;
    }
    *out = g_exec_code;
    return 0;
}
static int hook_wait(void* user, const char* name) {
    (void)user;
    log_call("wait", name);
    return (g_pending_mask & 8) ? WASMOS_SCRIPT_HOOK_PENDING : 0;
}
static int hook_service(void* user, const char* spec) {
    (void)user;
    log_call("service", spec);
    return (g_pending_mask & 16) ? WASMOS_SCRIPT_HOOK_PENDING : 0;
}
static void hook_echo(void* user, const char* text) {
    (void)user;
    log_call("echo", text);
}

static wasmos_script_ops_t g_ops = {
    .on_start = hook_start,
    .on_spawn = hook_spawn,
    .on_exec = hook_exec,
    .on_wait_svc = hook_wait,
    .on_service = hook_service,
    .on_echo = hook_echo,
};

static wasmos_script_runner_t g_runner;
static wasmos_script_state_t g_state;

static void fresh(void) {
    g_log[0] = '\0';
    g_pending_mask = 0;
    g_start_rc = 0;
    g_exec_code = 0;
    wasmos_script_state_dispose(&g_state);
    wasmos_script_state_init(&g_state);
}

/* Writes `body` to <dir>/<name> and returns the path in a static buffer
 * (one of four, so a case can hold a few at once). */
static const char* write_rc(const char* name, const char* body) {
    static char paths[4][320];
    static int next;
    char* p = paths[next++ % 4];
    snprintf(p, 320, RC_PREFIX "%s", name);
    if (g_written_n < (int)(sizeof(g_written) / sizeof(g_written[0]))) {
        static char names[16][320];
        snprintf(names[g_written_n], 320, "%s", p);
        g_written[g_written_n] = names[g_written_n];
        g_written_n++;
    }
    FILE* f = fopen(p, "w");
    if (f) {
        fputs(body, f);
        fclose(f);
    }
    return p;
}

/* Steps until something other than MORE. */
static int step_until_stop(void) {
    int r;
    do {
        r = wasmos_script_runner_step(&g_runner);
    } while (r == WASMOS_SCRIPT_STEP_MORE);
    return r;
}

/* The synchronous run executes every command in order, as before. */
static int test_run_executes_in_order(void) {
    fresh();
    g_exec_code = 4;
    const char* p = write_rc("a.rc",
                             "# comment\n"
                             "start /s/a\n"
                             "\n"
                             "spawn /s/b\n"
                             "exec /u/c\n"
                             "echo code=${?}\n"
                             "wait-svc gfx\n");
    if (wasmos_script_run(&g_state, &g_ops, p) != 0)
        return __LINE__;
    if (strcmp(g_log, "start:/s/a\nspawn:/s/b\nexec:/u/c\necho:code=4\nwait:gfx\n") != 0)
        return __LINE__;
    return 0;
}

/* A value as long as the CLI's longest shell value (CLI_ENV_VALUE_MAX less
 * the terminator) is kept whole, so `source` carries it back to the shell
 * unchanged. The 200-character export is longer than the kernel environment's
 * KENV_VAL_MAX value (128), a separate and shorter limit. */
static int test_a_long_export_is_kept_whole(void) {
    char value[201];
    char body[300];
    fresh();
    for (int i = 0; i < 200; ++i) {
        value[i] = (char)('a' + i % 26);
    }
    value[200] = '\0';
    snprintf(body, sizeof(body), "export LONGV=%s\n", value);
    const char* p = write_rc("long.rc", body);
    if (wasmos_script_run(&g_state, &g_ops, p) != 0)
        return __LINE__;
    if (!g_state.exports || strcmp(g_state.exports->pair.name, "LONGV") != 0)
        return __LINE__;
    if (strcmp(g_state.exports->pair.value, value) != 0)
        return __LINE__;
    return 0;
}

/* A pending hook suspends the runner: stepping again runs nothing until the
 * command is completed, and then the script continues where it stopped. */
static int test_pending_wait_suspends_until_complete(void) {
    fresh();
    g_pending_mask = 8;
    const char* p = write_rc("b.rc", "spawn /s/a\nwait-svc gfx\nspawn /s/b\n");
    if (wasmos_script_runner_start(&g_runner, &g_state, &g_ops, p) != 0)
        return __LINE__;
    if (step_until_stop() != WASMOS_SCRIPT_STEP_PENDING)
        return __LINE__;
    if (wasmos_script_runner_step(&g_runner) != WASMOS_SCRIPT_STEP_PENDING)
        return __LINE__;
    if (strcmp(g_log, "spawn:/s/a\nwait:gfx\n") != 0)
        return __LINE__;
    wasmos_script_runner_complete(&g_runner, 0, 0);
    if (step_until_stop() != WASMOS_SCRIPT_STEP_DONE)
        return __LINE__;
    if (strcmp(g_log, "spawn:/s/a\nwait:gfx\nspawn:/s/b\n") != 0)
        return __LINE__;
    return 0;
}

/* A pending exec reports its exit code through complete(), and ${?} sees it. */
static int test_pending_exec_exit_code_reaches_status(void) {
    fresh();
    g_pending_mask = 4;
    const char* p = write_rc("c.rc", "exec /u/x\necho rc=${?}\n");
    wasmos_script_runner_start(&g_runner, &g_state, &g_ops, p);
    if (step_until_stop() != WASMOS_SCRIPT_STEP_PENDING)
        return __LINE__;
    wasmos_script_runner_complete(&g_runner, 0, 7);
    if (step_until_stop() != WASMOS_SCRIPT_STEP_DONE)
        return __LINE__;
    if (strstr(g_log, "echo:rc=7\n") == 0)
        return __LINE__;
    return 0;
}

/* A pending start that completes with a failure fails the script on the next
 * step, as a synchronous failing start does; nothing after it runs. */
static int test_failed_pending_start_fails_the_script(void) {
    fresh();
    g_pending_mask = 1;
    const char* p = write_rc("d.rc", "start /s/a\nspawn /s/never\n");
    wasmos_script_runner_start(&g_runner, &g_state, &g_ops, p);
    if (step_until_stop() != WASMOS_SCRIPT_STEP_PENDING)
        return __LINE__;
    wasmos_script_runner_complete(&g_runner, -1, 0);
    if (wasmos_script_runner_step(&g_runner) != WASMOS_SCRIPT_STEP_ERROR)
        return __LINE__;
    if (strstr(g_log, "never") != 0 || g_runner.depth != 0)
        return __LINE__;

    fresh();
    g_start_rc = -1;
    p = write_rc("d2.rc", "start /s/a\nspawn /s/never\n");
    if (wasmos_script_run(&g_state, &g_ops, p) != WASMOS_ERR_SCRIPT_COMMAND_FAILED ||
        strstr(g_log, "never") != 0)
        return __LINE__;
    return 0;
}

/* A command going pending inside a nested file suspends the whole runner and
 * resumes in that file; the nested `script` hands its exit code back to the
 * parent when it ends, and a `source`d file shares the parent's variables. */
static int test_nested_files_resume_in_place(void) {
    fresh();
    g_pending_mask = 4;
    write_rc("child.rc", "spawn /c/1\nexec /c/2\nspawn /c/3\n");
    write_rc("lib.rc", "set V=from-lib\n");
    char body[512];
    snprintf(body,
             sizeof(body),
             "script " RC_PREFIX "child.rc\necho after=${?}\nsource " RC_PREFIX
             "lib.rc\necho v=${V}\n");
    const char* p = write_rc("parent.rc", body);
    wasmos_script_runner_start(&g_runner, &g_state, &g_ops, p);
    if (step_until_stop() != WASMOS_SCRIPT_STEP_PENDING)
        return __LINE__;
    if (g_runner.depth != 2)
        return __LINE__;
    wasmos_script_runner_complete(&g_runner, 0, 9);
    if (step_until_stop() != WASMOS_SCRIPT_STEP_DONE)
        return __LINE__;
    if (strcmp(g_log, "spawn:/c/1\nexec:/c/2\nspawn:/c/3\necho:after=9\necho:v=from-lib\n") != 0)
        return __LINE__;
    return 0;
}

/* The synchronous run cannot complete a pending command, so it fails rather
 * than skipping it. */
static int test_run_fails_on_a_pending_hook(void) {
    fresh();
    g_pending_mask = 2;
    const char* p = write_rc("e.rc", "spawn /s/a\nspawn /s/b\n");
    if (wasmos_script_run(&g_state, &g_ops, p) != WASMOS_ERR_SCRIPT_HOOK_PENDING)
        return __LINE__;
    if (strcmp(g_log, "spawn:/s/a\n") != 0)
        return __LINE__;
    return 0;
}

/* Nesting past WASMOS_SCRIPT_NEST_MAX fails the script instead of exhausting
 * the stack, and a nested file that does not exist fails it as before. */
static int test_nesting_limit_and_missing_file(void) {
    fresh();
    char body[400];
    snprintf(body, sizeof(body), "spawn /s/x\nsource " RC_PREFIX "self.rc\n");
    const char* p = write_rc("self.rc", body);
    if (wasmos_script_run(&g_state, &g_ops, p) != WASMOS_ERR_SCRIPT_NEST_TOO_DEEP)
        return __LINE__;
    int spawns = 0;
    for (const char* s = g_log; (s = strstr(s, "spawn:")) != 0; s++) {
        spawns++;
    }
    if (spawns != WASMOS_SCRIPT_NEST_MAX)
        return __LINE__;

    fresh();
    snprintf(body, sizeof(body), "script " RC_PREFIX "missing.rc\nspawn /s/never\n");
    p = write_rc("f.rc", body);
    if (wasmos_script_run(&g_state, &g_ops, p) != WASMOS_ERR_SCRIPT_CANNOT_OPEN ||
        strstr(g_log, "never") != 0)
        return __LINE__;
    return 0;
}

/* Skipped `if` branches never call a hook, so they never go pending. */
static int test_skipped_branch_calls_no_hook(void) {
    fresh();
    g_pending_mask = 2;
    const char* p = write_rc("g.rc", "if -f /no/such/file then\nspawn /s/a\nendif\n");
    if (wasmos_script_run(&g_state, &g_ops, p) != 0 || g_log[0] != '\0')
        return __LINE__;
    return 0;
}

/* A `service` line hands its whole expanded spec to the host, options and
 * `--` arguments included; a pending one suspends the runner like any other
 * command, and its failure does not fail the script. */
static int test_service_hands_over_the_whole_spec(void) {
    fresh();
    g_pending_mask = 16;
    const char* p = write_rc("s.rc",
                             "set SLOT=0\n"
                             "service cli@tty${SLOT}  /s/cli.wap restart=always tty=${SLOT} -- -q\n"
                             "spawn /s/after\n");
    if (wasmos_script_runner_start(&g_runner, &g_state, &g_ops, p) != 0)
        return __LINE__;
    if (step_until_stop() != WASMOS_SCRIPT_STEP_PENDING)
        return __LINE__;
    if (strcmp(g_log, "service:cli@tty0  /s/cli.wap restart=always tty=0 -- -q\n") != 0)
        return __LINE__;
    wasmos_script_runner_complete(&g_runner, -1, 0);
    if (step_until_stop() != WASMOS_SCRIPT_STEP_DONE)
        return __LINE__;
    if (strstr(g_log, "spawn:/s/after\n") == 0)
        return __LINE__;
    return 0;
}

/* A host that does not supervise ignores `service` lines. */
static int test_service_without_a_hook_is_ignored(void) {
    wasmos_script_ops_t ops = g_ops;
    fresh();
    ops.on_service = 0;
    const char* p = write_rc("t.rc", "service logger /s/logger.wap\nspawn /s/b\n");
    if (wasmos_script_run(&g_state, &ops, p) != 0)
        return __LINE__;
    if (strcmp(g_log, "spawn:/s/b\n") != 0)
        return __LINE__;
    return 0;
}

/* A host that loads files (on_load) is asked for each file by path, the
 * runner waits for it, and runs the text it is handed -- the top-level file
 * and a nested one alike -- without opening any file itself. */
static int g_reads;   /* on_read calls since fresh() */
static int g_unloads; /* on_unload calls since fresh() */
static int g_read_rc; /* what on_read answers */

static int hook_load(void* user, const char* path) {
    (void)user;
    log_call("load", path);
    return WASMOS_SCRIPT_HOOK_PENDING;
}
static int hook_read(void* user) {
    (void)user;
    g_reads++;
    return g_read_rc;
}
static void hook_unload(void* user) {
    (void)user;
    g_unloads++;
}

/* `ops` set up as a host that loads files. */
static void host_loads(wasmos_script_ops_t* ops) {
    g_reads = 0;
    g_unloads = 0;
    g_read_rc = WASMOS_SCRIPT_HOOK_PENDING;
    ops->on_load = hook_load;
    ops->on_read = hook_read;
    ops->on_unload = hook_unload;
}

/* Feeds `body` whole, then the end of the file. */
static int32_t feed_whole(const char* body) {
    int32_t rc = wasmos_script_runner_feed(&g_runner, body, (int32_t)strlen(body));
    return rc != 0 ? rc : wasmos_script_runner_feed(&g_runner, 0, 0);
}

static int32_t feed_text(const char* body) {
    return wasmos_script_runner_feed(&g_runner, body, (int32_t)strlen(body));
}

static int test_a_host_loaded_script_runs_the_text_it_is_handed(void) {
    wasmos_script_ops_t ops = g_ops;
    const char* top = "spawn /s/a\nscript " RC_PREFIX "never_written.rc\necho after=${?}\n";
    fresh();
    host_loads(&ops);
    if (wasmos_script_runner_start(&g_runner, &g_state, &ops, RC_PREFIX "top.rc") != 0)
        return __LINE__;
    if (wasmos_script_runner_step(&g_runner) != WASMOS_SCRIPT_STEP_PENDING)
        return __LINE__;
    if (feed_whole(top) != 0)
        return __LINE__;
    if (step_until_stop() != WASMOS_SCRIPT_STEP_PENDING)
        return __LINE__;
    /* The nested file is the host's to read too: it was never written. */
    if (feed_whole("exec /u/b\n") != 0)
        return __LINE__;
    g_exec_code = 6;
    if (step_until_stop() != WASMOS_SCRIPT_STEP_DONE)
        return __LINE__;
    if (strcmp(g_log,
               "load:" RC_PREFIX "top.rc\nspawn:/s/a\nload:" RC_PREFIX
               "never_written.rc\nexec:/u/b\necho:after=6\n") != 0)
        return __LINE__;
    if (g_reads != 0 || g_unloads != 2)
        return __LINE__;
    return 0;
}

/* A file the host cannot read fails the script as one that cannot be opened. */
static int test_a_file_the_host_cannot_read_fails_the_script(void) {
    wasmos_script_ops_t ops = g_ops;
    fresh();
    host_loads(&ops);
    if (wasmos_script_runner_start(&g_runner, &g_state, &ops, RC_PREFIX "gone.rc") != 0)
        return __LINE__;
    if (wasmos_script_runner_feed(&g_runner, 0, WASMOS_ERR_FS_NOT_FOUND) != 0)
        return __LINE__;
    if (wasmos_script_runner_step(&g_runner) != WASMOS_SCRIPT_STEP_ERROR)
        return __LINE__;
    if (g_runner.error != WASMOS_ERR_FS_NOT_FOUND || g_unloads != 1)
        return __LINE__;
    if (wasmos_script_runner_step(&g_runner) != WASMOS_SCRIPT_STEP_DONE)
        return __LINE__;
    return 0;
}

/* A host-loaded line longer than the line buffer is split as fgets splits it. */
static int test_a_long_host_loaded_line_is_split_as_fgets_splits_it(void) {
    static char longline[WASMOS_SCRIPT_LINE_MAX + 32];
    wasmos_script_ops_t ops = g_ops;
    fresh();
    host_loads(&ops);
    memset(longline, 'x', sizeof(longline));
    memcpy(longline, "echo ", 5);
    longline[sizeof(longline) - 2] = '\n';
    longline[sizeof(longline) - 1] = '\0';
    if (wasmos_script_runner_start(&g_runner, &g_state, &ops, RC_PREFIX "long.rc") != 0)
        return __LINE__;
    if (feed_whole(longline) != 0)
        return __LINE__;
    if (step_until_stop() != WASMOS_SCRIPT_STEP_DONE)
        return __LINE__;
    /* The first WASMOS_SCRIPT_LINE_MAX - 1 bytes are one line, "echo " and 250
     * x; the rest of the line is a line of its own, which names no command. */
    char expected[WASMOS_SCRIPT_LINE_MAX + 64];
    int n = snprintf(expected, sizeof(expected), "load:" RC_PREFIX "long.rc\necho:");
    memset(expected + n, 'x', WASMOS_SCRIPT_LINE_MAX - 1 - 5);
    n += WASMOS_SCRIPT_LINE_MAX - 1 - 5;
    snprintf(expected + n, sizeof(expected) - (size_t)n, "\n");
    if (strcmp(g_log, expected) != 0)
        return __LINE__;
    return 0;
}

/* Regression: #817 -- wasmos_script_runner_complete cleared any pending state,
 * a load included, so a completion that arrived while the runner waited for a
 * file's text (a stray one, or one meant for a command already finished)
 * ended the wait with no text, and the script "succeeded" without running a
 * line. A runner waiting for a file ignores a completion. */
static int test_a_stray_completion_does_not_end_a_load(void) {
    wasmos_script_ops_t ops = g_ops;
    fresh();
    host_loads(&ops);
    if (wasmos_script_runner_start(&g_runner, &g_state, &ops, RC_PREFIX "slow.rc") != 0)
        return __LINE__;
    wasmos_script_runner_complete(&g_runner, 0, 0);
    if (wasmos_script_runner_step(&g_runner) != WASMOS_SCRIPT_STEP_PENDING)
        return __LINE__;
    if (feed_whole("spawn /s/a\n") != 0)
        return __LINE__;
    if (step_until_stop() != WASMOS_SCRIPT_STEP_DONE)
        return __LINE__;
    if (strcmp(g_log, "load:" RC_PREFIX "slow.rc\nspawn:/s/a\n") != 0)
        return __LINE__;
    return 0;
}

/* Regression: #817 -- `source /dev/tty` froze the shell: the runner ran a
 * host-loaded file only once its whole text had been read, and a terminal
 * never ends. Each line runs as soon as it is whole; the runner asks for more
 * only when it holds no whole line, and the end of the text ends the file. */
static int test_a_fed_line_runs_as_soon_as_it_is_whole(void) {
    wasmos_script_ops_t ops = g_ops;
    fresh();
    host_loads(&ops);
    if (wasmos_script_runner_start(&g_runner, &g_state, &ops, "/dev/tty") != 0)
        return __LINE__;
    if (feed_text("spawn /s/a\nspa") != 0)
        return __LINE__;
    if (step_until_stop() != WASMOS_SCRIPT_STEP_PENDING)
        return __LINE__;
    if (strcmp(g_log, "load:/dev/tty\nspawn:/s/a\n") != 0 || g_reads != 1)
        return __LINE__;
    /* Still waiting: a step asks for nothing more. */
    if (wasmos_script_runner_step(&g_runner) != WASMOS_SCRIPT_STEP_PENDING || g_reads != 1)
        return __LINE__;
    if (feed_text("wn /s/b") != 0 || step_until_stop() != WASMOS_SCRIPT_STEP_PENDING)
        return __LINE__;
    if (strcmp(g_log, "load:/dev/tty\nspawn:/s/a\n") != 0 || g_reads != 2)
        return __LINE__;
    if (feed_text("\n") != 0 || step_until_stop() != WASMOS_SCRIPT_STEP_PENDING)
        return __LINE__;
    if (strcmp(g_log, "load:/dev/tty\nspawn:/s/a\nspawn:/s/b\n") != 0 || g_reads != 3)
        return __LINE__;
    if (g_unloads != 0)
        return __LINE__;
    if (wasmos_script_runner_feed(&g_runner, 0, 0) != 0)
        return __LINE__;
    if (step_until_stop() != WASMOS_SCRIPT_STEP_DONE || g_unloads != 1)
        return __LINE__;
    return 0;
}

/* The last line of a file needs no newline once the end is fed, and a line
 * longer than the line buffer runs once WASMOS_SCRIPT_LINE_MAX - 1 bytes of it
 * have arrived, as fgets splits it. */
static int test_a_fed_line_ends_at_the_end_or_the_line_limit(void) {
    char piece[100];
    wasmos_script_ops_t ops = g_ops;
    fresh();
    host_loads(&ops);
    memset(piece, 'x', sizeof(piece));
    if (wasmos_script_runner_start(&g_runner, &g_state, &ops, RC_PREFIX "p.rc") != 0)
        return __LINE__;
    if (feed_text("echo ") != 0)
        return __LINE__;
    /* 5 + 2 * 100 bytes: no whole line yet. */
    for (int i = 0; i < 2; i++) {
        if (step_until_stop() != WASMOS_SCRIPT_STEP_PENDING)
            return __LINE__;
        if (wasmos_script_runner_feed(&g_runner, piece, (int32_t)sizeof(piece)) != 0)
            return __LINE__;
    }
    if (step_until_stop() != WASMOS_SCRIPT_STEP_PENDING || g_log[0] != 'l' ||
        strstr(g_log, "echo:") != 0)
        return __LINE__;
    /* 305 bytes: the first 255 are a line. */
    if (wasmos_script_runner_feed(&g_runner, piece, (int32_t)sizeof(piece)) != 0)
        return __LINE__;
    if (step_until_stop() != WASMOS_SCRIPT_STEP_PENDING || strstr(g_log, "echo:x") == 0)
        return __LINE__;
    if (feed_text("\nspawn /s/last") != 0 || wasmos_script_runner_feed(&g_runner, 0, 0) != 0)
        return __LINE__;
    if (step_until_stop() != WASMOS_SCRIPT_STEP_DONE || strstr(g_log, "spawn:/s/last\n") == 0)
        return __LINE__;
    return 0;
}

/* Text nobody asked for is refused: with no file open, for a file the runner
 * reads itself, and after the end of a file was fed. */
static int test_a_feed_nobody_asked_for_is_refused(void) {
    wasmos_script_ops_t ops = g_ops;
    const char* p = write_rc("own.rc", "wait-svc x\n");
    fresh();
    g_pending_mask = 8;
    memset(&g_runner, 0, sizeof(g_runner));
    if (feed_text("spawn /s/a\n") != WASMOS_ERR_SCRIPT_NOT_LOADING)
        return __LINE__;
    if (wasmos_script_runner_feed(0, 0, 0) != WASMOS_ERR_SCRIPT_BAD_ARGS)
        return __LINE__;
    if (wasmos_script_runner_start(&g_runner, &g_state, &g_ops, p) != 0)
        return __LINE__;
    if (feed_text("spawn /s/a\n") != WASMOS_ERR_SCRIPT_NOT_LOADING)
        return __LINE__;
    wasmos_script_runner_abort(&g_runner);
    fresh();
    host_loads(&ops);
    g_pending_mask = 8;
    if (wasmos_script_runner_start(&g_runner, &g_state, &ops, RC_PREFIX "h.rc") != 0)
        return __LINE__;
    if (feed_whole("wait-svc x\n") != 0)
        return __LINE__;
    if (wasmos_script_runner_feed(&g_runner, 0, 0) != WASMOS_ERR_SCRIPT_NOT_LOADING)
        return __LINE__;
    if (step_until_stop() != WASMOS_SCRIPT_STEP_PENDING)
        return __LINE__;
    /* A feed is no completion: the wait-svc is still pending. */
    if (feed_text("spawn /s/a\n") != WASMOS_ERR_SCRIPT_NOT_LOADING ||
        wasmos_script_runner_step(&g_runner) != WASMOS_SCRIPT_STEP_PENDING)
        return __LINE__;
    wasmos_script_runner_complete(&g_runner, 0, 0);
    if (step_until_stop() != WASMOS_SCRIPT_STEP_DONE ||
        strcmp(g_log, "load:" RC_PREFIX "h.rc\nwait:x\n") != 0)
        return __LINE__;
    return 0;
}

/* A read that fails, or a read the host refuses to start, fails the script;
 * every loaded file is unloaded exactly once, newest first. */
static int test_a_failed_read_fails_the_script_and_unloads_every_file(void) {
    wasmos_script_ops_t ops = g_ops;
    fresh();
    host_loads(&ops);
    if (wasmos_script_runner_start(&g_runner, &g_state, &ops, RC_PREFIX "a.rc") != 0)
        return __LINE__;
    if (feed_text("source " RC_PREFIX "b.rc\n") != 0)
        return __LINE__;
    if (step_until_stop() != WASMOS_SCRIPT_STEP_PENDING)
        return __LINE__;
    if (feed_text("spawn /s/b\n") != 0 || step_until_stop() != WASMOS_SCRIPT_STEP_PENDING)
        return __LINE__;
    if (wasmos_script_runner_feed(&g_runner, 0, WASMOS_ERR_FS_IO) != 0)
        return __LINE__;
    if (wasmos_script_runner_step(&g_runner) != WASMOS_SCRIPT_STEP_ERROR)
        return __LINE__;
    if (g_runner.error != WASMOS_ERR_FS_IO || g_unloads != 2 || g_runner.depth != 0)
        return __LINE__;

    fresh();
    host_loads(&ops);
    g_read_rc = -1;
    if (wasmos_script_runner_start(&g_runner, &g_state, &ops, RC_PREFIX "c.rc") != 0)
        return __LINE__;
    if (feed_text("spawn /s/c") != 0)
        return __LINE__;
    if (step_until_stop() != WASMOS_SCRIPT_STEP_ERROR)
        return __LINE__;
    if (g_runner.error != WASMOS_ERR_SCRIPT_CANNOT_OPEN || g_unloads != 1)
        return __LINE__;

    /* An abort unloads a file whose text never came. */
    fresh();
    host_loads(&ops);
    if (wasmos_script_runner_start(&g_runner, &g_state, &ops, RC_PREFIX "d.rc") != 0)
        return __LINE__;
    wasmos_script_runner_abort(&g_runner);
    if (g_unloads != 1)
        return __LINE__;
    wasmos_script_runner_abort(&g_runner);
    if (g_unloads != 1)
        return __LINE__;
    return 0;
}

/* A host with on_load must supply on_read. */
static int test_on_load_without_on_read_is_refused(void) {
    wasmos_script_ops_t ops = g_ops;
    fresh();
    host_loads(&ops);
    ops.on_read = 0;
    if (wasmos_script_runner_start(&g_runner, &g_state, &ops, RC_PREFIX "x.rc") !=
        WASMOS_ERR_SCRIPT_BAD_ARGS)
        return __LINE__;
    if (strstr(g_log, "load:") != 0)
        return __LINE__;
    return 0;
}

/* Regression: #817 -- the public script API returned a bare -1 for every
 * failure. Each failure is a packed code from the script domain
 * (abi/errors.yaml). */
static int test_the_public_api_names_its_failures(void) {
    char out[16];
    int newline = 1;
    fresh();
    if (wasmos_script_runner_start(0, &g_state, &g_ops, "/x") != WASMOS_ERR_SCRIPT_BAD_ARGS)
        return __LINE__;
    if (wasmos_script_runner_start(&g_runner, &g_state, &g_ops, RC_PREFIX "absent.rc") !=
        WASMOS_ERR_SCRIPT_CANNOT_OPEN)
        return __LINE__;
    if (wasmos_script_run(&g_state, &g_ops, RC_PREFIX "absent.rc") != WASMOS_ERR_SCRIPT_CANNOT_OPEN)
        return __LINE__;
    if (wasmos_script_run(&g_state, 0, "/x") != WASMOS_ERR_SCRIPT_BAD_ARGS)
        return __LINE__;
    if (wasmos_script_echo_expand(0, 0, 0, out, (int32_t)sizeof(out), &newline) !=
        WASMOS_ERR_SCRIPT_BAD_ARGS)
        return __LINE__;
    if (wasmos_script_echo_expand("\"open", 0, 0, out, (int32_t)sizeof(out), &newline) !=
        WASMOS_ERR_SCRIPT_EXPAND)
        return __LINE__;
    if (wasmos_script_echo_expand(
            "far too long for it", 0, 0, out, (int32_t)sizeof(out), &newline) !=
        WASMOS_ERR_SCRIPT_EXPAND)
        return __LINE__;
    return 0;
}

/* echo -e decodes \e to ESC, so a script can write an SGR sequence; without
 * -e the backslash is dropped and the letter kept. */
static int test_echo_e_decodes_escape(void) {
    char out[32];
    int newline = 0;
    if (wasmos_script_echo_expand(
            "-e \"\\e[31mx\\n\"", 0, 0, out, (int32_t)sizeof(out), &newline) != 0)
        return __LINE__;
    if (strcmp(out, "\x1b[31mx\n") != 0 || newline != 1)
        return __LINE__;
    if (wasmos_script_echo_expand("\\e[0m", 0, 0, out, (int32_t)sizeof(out), &newline) != 0)
        return __LINE__;
    if (strcmp(out, "e[0m") != 0)
        return __LINE__;
    return 0;
}

int main(void) {
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_run_executes_in_order),
        WASMOS_TEST_CASE(test_echo_e_decodes_escape),
        WASMOS_TEST_CASE(test_a_long_export_is_kept_whole),
        WASMOS_TEST_CASE(test_pending_wait_suspends_until_complete),
        WASMOS_TEST_CASE(test_pending_exec_exit_code_reaches_status),
        WASMOS_TEST_CASE(test_failed_pending_start_fails_the_script),
        WASMOS_TEST_CASE(test_nested_files_resume_in_place),
        WASMOS_TEST_CASE(test_run_fails_on_a_pending_hook),
        WASMOS_TEST_CASE(test_nesting_limit_and_missing_file),
        WASMOS_TEST_CASE(test_skipped_branch_calls_no_hook),
        WASMOS_TEST_CASE(test_service_hands_over_the_whole_spec),
        WASMOS_TEST_CASE(test_service_without_a_hook_is_ignored),
        WASMOS_TEST_CASE(test_a_host_loaded_script_runs_the_text_it_is_handed),
        WASMOS_TEST_CASE(test_a_file_the_host_cannot_read_fails_the_script),
        WASMOS_TEST_CASE(test_a_long_host_loaded_line_is_split_as_fgets_splits_it),
        WASMOS_TEST_CASE(test_a_stray_completion_does_not_end_a_load),
        WASMOS_TEST_CASE(test_the_public_api_names_its_failures),
        WASMOS_TEST_CASE(test_a_fed_line_runs_as_soon_as_it_is_whole),
        WASMOS_TEST_CASE(test_a_fed_line_ends_at_the_end_or_the_line_limit),
        WASMOS_TEST_CASE(test_a_feed_nobody_asked_for_is_refused),
        WASMOS_TEST_CASE(test_a_failed_read_fails_the_script_and_unloads_every_file),
        WASMOS_TEST_CASE(test_on_load_without_on_read_is_refused),
    };
    const int groups = (int)(sizeof(cases) / sizeof(cases[0]));
    int rc = wasmos_test_run_all(cases, groups);
    for (int i = 0; i < g_written_n; ++i) {
        (void)remove(g_written[i]);
    }
    if (rc != 0) {
        return 1;
    }
    printf("test_libc_script_runner: %d groups passed\n", groups);
    return 0;
}
