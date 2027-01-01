/* Host unit test for the order a link set's library search tries its
 * directories (src/kernel/process_manager_lib_search.c,
 * pm_lib_search_dir; docs/architecture/41-dynamic-libraries.md, "Naming and
 * Search"). Built twice, as the two configurations compile it: with
 * WASMOS_EXAMPLES_VOLUME=1 the examples volume's /examples/lib follows
 * /user/lib, with 0 it is not searched. In both, the system directory is
 * first, so no later directory can replace a system library, and the
 * requester's own directory is last.
 *
 * Each case returns 0 to pass or __LINE__ to fail, and wasmos_test_run_all stops
 * at the first failure (test_shuffle.h). */

#include "process_manager_internal.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "test_shuffle.h"

/* The directories before the requester's own, in the order they are tried. */
static const char* const k_expected[] = {
    "/wasmos/system/lib",
    "/user/lib",
#if WASMOS_EXAMPLES_VOLUME
    "/examples/lib",
#endif
};

#define EXPECTED_DIRS ((uint32_t)(sizeof(k_expected) / sizeof(k_expected[0])))

/* The requester's directory: a probe on the examples volume. */
static const char k_own[] = "/examples/probes";

static int dir_is(uint32_t step, const char* own, uint32_t own_len, const char* want) {
    const char* dir = NULL;
    uint32_t len = 0;
    if (pm_lib_search_dir(step, own, own_len, &dir, &len) != 1) {
        return 0;
    }
    return len == strlen(want) && memcmp(dir, want, len) == 0;
}

/* The fixed directories come first, the system's at step 0. */
static int test_the_fixed_directories_come_first_in_order(void) {
    for (uint32_t step = 0; step < EXPECTED_DIRS; ++step) {
        if (!dir_is(step, k_own, (uint32_t)strlen(k_own), k_expected[step])) {
            return __LINE__;
        }
    }
    return 0;
}

/* /examples/lib is searched only in a configuration with the volume, and after
 * the system directory and /user/lib. */
static int test_the_examples_directory_follows_the_configuration(void) {
    const char* dir = NULL;
    uint32_t len = 0;
    int found = -1;
    for (uint32_t step = 0; pm_lib_search_dir(step, NULL, 0u, &dir, &len) >= 0; ++step) {
        if (len == strlen("/examples/lib") && memcmp(dir, "/examples/lib", len) == 0) {
            found = (int)step;
        }
        dir = NULL;
        len = 0;
    }
#if WASMOS_EXAMPLES_VOLUME
    if (found != 2) {
        return __LINE__;
    }
#else
    if (found != -1) {
        return __LINE__;
    }
#endif
    return 0;
}

/* The requester's directory is the last step, and the search ends after it. */
static int test_the_requesters_directory_is_last(void) {
    if (!dir_is(EXPECTED_DIRS, k_own, (uint32_t)strlen(k_own), k_own)) {
        return __LINE__;
    }
    const char* dir = NULL;
    uint32_t len = 0;
    if (pm_lib_search_dir(EXPECTED_DIRS + 1u, k_own, (uint32_t)strlen(k_own), &dir, &len) != -1) {
        return __LINE__;
    }
    return 0;
}

/* A requester whose path names no directory skips that step, and the search
 * still ends after it. */
static int test_a_requester_without_a_directory_skips_its_step(void) {
    const char* dir = NULL;
    uint32_t len = 0;
    if (pm_lib_search_dir(EXPECTED_DIRS, NULL, 0u, &dir, &len) != 0 || dir != NULL) {
        return __LINE__;
    }
    if (pm_lib_search_dir(EXPECTED_DIRS + 1u, NULL, 0u, &dir, &len) != -1) {
        return __LINE__;
    }
    return 0;
}

int main(void) {
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_the_fixed_directories_come_first_in_order),
        WASMOS_TEST_CASE(test_the_examples_directory_follows_the_configuration),
        WASMOS_TEST_CASE(test_the_requesters_directory_is_last),
        WASMOS_TEST_CASE(test_a_requester_without_a_directory_skips_its_step),
    };
    if (wasmos_test_run_all(cases, (int)(sizeof(cases) / sizeof(cases[0]))) != 0) {
        return 1;
    }
    printf("test_pm_lib_search (examples volume %d): ok\n", WASMOS_EXAMPLES_VOLUME);
    return 0;
}
