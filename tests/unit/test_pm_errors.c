/* Host unit test for how the process manager answers a refused spawn
 * (src/kernel/process_manager_errors.c): the code a one-word reply carries
 * (pm_spawn_refusal) and the cause chain a watched spawn's descriptor carries
 * (pm_spawn_error; docs/architecture/34-abi-idl-and-error-model.md,
 * Propagation policy).
 *
 * Regression: #617 -- the kernel's process-creation failure reached the
 * requester as proc_spawn.SPAWN_FAILED alone, its cause gone.
 *
 * Each case returns 0 to pass or __LINE__ to fail, and wasmos_test_run_all stops
 * at the first failure (test_shuffle.h). */

#include "process_manager_internal.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "test_shuffle.h"

#define PM_PID 3u

/* A process-domain failure is the cause under the head, and the head is what
 * the one-word reply says. */
static int test_a_process_failure_is_wrapped_under_the_head(void) {
    wasmos_error_t err;
    char text[256];
    wasmos_error_init(&err);
    int32_t head = pm_spawn_error(
        &err, WASMOS_ERR_PROCESS_TABLE_FULL, WASMOS_ERR_PROC_SPAWN_SPAWN_FAILED, PM_PID);
    if (head != WASMOS_ERR_PROC_SPAWN_SPAWN_FAILED ||
        wasmos_error_head(&err) != WASMOS_ERR_PROC_SPAWN_SPAWN_FAILED) {
        return __LINE__;
    }
    if (wasmos_error_unwrap(&err) != WASMOS_ERR_PROCESS_TABLE_FULL ||
        wasmos_error_root(&err) != WASMOS_ERR_PROCESS_TABLE_FULL || err.chain[2].domain != 0) {
        return __LINE__;
    }
    if (err.chain[0].origin != PM_PID || err.chain[1].origin != 0u || err.flags != 0u) {
        return __LINE__;
    }
    (void)wasmos_strerror_chain(&err, text, sizeof(text));
    printf("  %s\n", text);
    if (strstr(text, " <- process: ") == 0) {
        return __LINE__;
    }
    return 0;
}

/* The head is the path's own code: a module spawn answers proc_pm. */
static int test_the_head_is_the_paths_own_code(void) {
    wasmos_error_t err;
    wasmos_error_init(&err);
    int32_t head = pm_spawn_error(
        &err, WASMOS_ERR_PROCESS_KERNEL_STACK, WASMOS_ERR_PROC_PM_SPAWN_FAILED, PM_PID);
    if (head != WASMOS_ERR_PROC_PM_SPAWN_FAILED ||
        wasmos_error_head(&err) != WASMOS_ERR_PROC_PM_SPAWN_FAILED ||
        wasmos_error_unwrap(&err) != WASMOS_ERR_PROCESS_KERNEL_STACK) {
        return __LINE__;
    }
    return 0;
}

/* A step of the process manager's own is the answer itself, with no cause. */
static int test_a_process_manager_step_stands_alone(void) {
    wasmos_error_t err;
    wasmos_error_init(&err);
    int32_t head = pm_spawn_error(
        &err, WASMOS_ERR_PROC_SPAWN_APP_SLOT_ALLOC, WASMOS_ERR_PROC_SPAWN_SPAWN_FAILED, PM_PID);
    if (head != WASMOS_ERR_PROC_SPAWN_APP_SLOT_ALLOC ||
        wasmos_error_head(&err) != WASMOS_ERR_PROC_SPAWN_APP_SLOT_ALLOC ||
        wasmos_error_unwrap(&err) != WASMOS_ERR_NONE || err.chain[0].origin != PM_PID) {
        return __LINE__;
    }
    return 0;
}

/* A code from neither domain (a bare -1 from an argument check) answers the
 * head alone rather than leaking an unspecific code. */
static int test_an_unnamed_failure_answers_the_head(void) {
    wasmos_error_t err;
    wasmos_error_init(&err);
    if (pm_spawn_error(&err, -1, WASMOS_ERR_PROC_SPAWN_SPAWN_FAILED, PM_PID) !=
            WASMOS_ERR_PROC_SPAWN_SPAWN_FAILED ||
        wasmos_error_head(&err) != WASMOS_ERR_PROC_SPAWN_SPAWN_FAILED ||
        wasmos_error_unwrap(&err) != WASMOS_ERR_NONE) {
        return __LINE__;
    }
    if (pm_spawn_refusal(-1, WASMOS_ERR_PROC_PM_INVALID_MODULE) !=
            WASMOS_ERR_PROC_PM_INVALID_MODULE ||
        pm_spawn_refusal(WASMOS_ERR_PROCESS_TABLE_FULL, WASMOS_ERR_PROC_SPAWN_SPAWN_FAILED) !=
            WASMOS_ERR_PROC_SPAWN_SPAWN_FAILED ||
        pm_spawn_refusal(WASMOS_ERR_PROC_SPAWN_UNTRUSTED, WASMOS_ERR_PROC_SPAWN_SPAWN_FAILED) !=
            WASMOS_ERR_PROC_SPAWN_UNTRUSTED) {
        return __LINE__;
    }
    return 0;
}

int main(void) {
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_a_process_failure_is_wrapped_under_the_head),
        WASMOS_TEST_CASE(test_the_head_is_the_paths_own_code),
        WASMOS_TEST_CASE(test_a_process_manager_step_stands_alone),
        WASMOS_TEST_CASE(test_an_unnamed_failure_answers_the_head),
    };
    if (wasmos_test_run_all(cases, (int)(sizeof(cases) / sizeof(cases[0]))) != 0) {
        return 1;
    }
    printf("test_pm_errors: ok\n");
    return 0;
}
