/* process.c - process-level stdlib: exit/abort, getenv over the process
 * environment host calls, and system(), which has no command processor to run. */
#include "stdlib.h"
#include "stdio.h"
#include "string.h"
#include "wasmos/api.h"
#include "stdio_internal.h"

#include <stdint.h>

void (*libc_exit_flush_hook)(void) = NULL;

void exit(int status) {
    if (libc_exit_flush_hook) {
        libc_exit_flush_hook();
    }
    (void)wasmos_proc_exit(status);
    /* proc_exit does not return (abi/hostcalls.yaml); this keeps the
     * declaration's noreturn promise if a runtime ever lets it. */
    for (;;) {
        (void)wasmos_sched_yield();
    }
}

/* 134 is the status a POSIX shell reports for a SIGABRT death (128 + 6), so
 * an aborted guest reads the same way in an exit-status listing. Streams are
 * not flushed, as ISO C permits. */
void abort(void) {
    (void)wasmos_proc_exit(134);
    for (;;) {
        (void)wasmos_sched_yield();
    }
}

void wasmos_assert_fail(const char* expr, const char* file, int line) {
    printf("assertion failed: %s (%s:%d)\n", expr ? expr : "?", file ? file : "?", line);
    abort();
}

/* getenv returns one static buffer, which the next getenv() call overwrites,
 * as ISO C permits. A value longer than the buffer is truncated to it. */
#define WASMOS_GETENV_MAX 256

char* getenv(const char* name) {
    static char value[WASMOS_GETENV_MAX];
    size_t len;
    int32_t got;

    if (!name || !*name) {
        return NULL;
    }
    len = strlen(name);
    got = wasmos_env_get(name, (int32_t)len, value, (int32_t)sizeof(value));
    if (got < 0) {
        return NULL;
    }
    return value;
}

int system(const char* command) {
    return command ? -1 : 0;
}
