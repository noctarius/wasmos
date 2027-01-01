/* Host unit test for the process manager's sysfs data (pm_sysfs_format.c):
 * the token layout, the escaping of a service name into one path component,
 * the packing of LIST and LOOKUP entries in the registration format, and the
 * value text. The IPC half (process_manager_sysfs.c) is exercised by
 * tests/test_sysfs.py.
 *
 * Each case returns 0 to pass or __LINE__ to fail, and wasmos_test_run_all
 * stops at the first failure (test_shuffle.h). */

#include "pm_sysfs_format.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "test_shuffle.h"
#include "wasmos_driver_abi.h"

/* A token keeps its group and its payload apart: the largest payload a group
 * holds does not spill into the group byte. */
static int test_token_round_trip(void) {
    uint64_t t = pmsys_token(PMSYS_GROUP_INSTANCE, ((uint64_t)0xFFFFFFu << 32) | 0xFFFFFFFFu);
    if (pmsys_token_group(t) != PMSYS_GROUP_INSTANCE)
        return __LINE__;
    if (pmsys_token_payload(t) != (((uint64_t)0xFFFFFFu << 32) | 0xFFFFFFFFu))
        return __LINE__;
    /* A payload wider than 56 bits is cut, not carried into the group. */
    if (pmsys_token_group(pmsys_token(PMSYS_GROUP_PROC, ~0ull)) != PMSYS_GROUP_PROC)
        return __LINE__;
    if (pmsys_token(PMSYS_GROUP_PROC, 0) == pmsys_token(PMSYS_GROUP_SERVICE, 0))
        return __LINE__;
    return 0;
}

/* '/' and '%' are written as their escapes, everything else as it is, so the
 * escape is reversible and two names never share a component. */
static int test_escape_name(void) {
    char out[64];
    if (pmsys_escape_name("fs.vfs", out, sizeof(out)) != 6 || strcmp(out, "fs.vfs") != 0)
        return __LINE__;
    if (pmsys_escape_name("tmpfs/home/user", out, sizeof(out)) != 19 ||
        strcmp(out, "tmpfs%2Fhome%2Fuser") != 0)
        return __LINE__;
    if (pmsys_escape_name("a%2Fb", out, sizeof(out)) != 7 || strcmp(out, "a%252Fb") != 0)
        return __LINE__;
    char other[64];
    if (pmsys_escape_name("a/b", other, sizeof(other)) < 0 || strcmp(out, other) == 0)
        return __LINE__;
    if (pmsys_escape_name("", out, sizeof(out)) != 0 || out[0] != '\0')
        return __LINE__;
    return 0;
}

/* An escaped name that does not fit is refused whole, with the output left
 * empty rather than holding a prefix that names another service. */
static int test_escape_name_does_not_truncate(void) {
    char out[8];
    strcpy(out, "garbage");
    if (pmsys_escape_name("abc/def", out, sizeof(out)) != -1 || out[0] != '\0')
        return __LINE__;
    /* Exactly cap - 1 bytes fit. */
    if (pmsys_escape_name("abcdefg", out, sizeof(out)) != 7)
        return __LINE__;
    if (pmsys_escape_name(0, out, sizeof(out)) != -1 || pmsys_escape_name("a", 0, 4) != -1)
        return __LINE__;
    return 0;
}

/* The longest service name, every byte escaped, fits the buffer the owner
 * sizes for it (3 * (WASMOS_SVC_NAME_MAX - 1) + 1). */
static int test_escape_name_longest(void) {
    char name[WASMOS_SVC_NAME_MAX];
    char out[3u * (WASMOS_SVC_NAME_MAX - 1u) + 1u];
    memset(name, '/', sizeof(name) - 1u);
    name[sizeof(name) - 1u] = '\0';
    if (pmsys_escape_name(name, out, sizeof(out)) != (int)(3u * (WASMOS_SVC_NAME_MAX - 1u)))
        return __LINE__;
    return 0;
}

/* Entries are packed header, name, target with no padding, as sysfs reads a
 * LIST page; a second entry begins at the byte after the first's target. */
static int test_put_entry_packs_without_padding(void) {
    uint8_t buf[128];
    uint32_t pos = 0;
    wasmos_sysfs_entry_t e;
    if (pmsys_put_entry(buf, sizeof(buf), &pos, 7, 9, SYSFS_NODE_LINK, "0", 1, "../x", 4) != 0)
        return __LINE__;
    if (pos != sizeof(e) + 5u)
        return __LINE__;
    memcpy(&e, buf, sizeof(e));
    if (e.parent_token != 7 || e.token != 9 || e.kind != SYSFS_NODE_LINK || e.flags != 0 ||
        e.name_len != 1 || e.target_len != 4 || e.reserved != 0)
        return __LINE__;
    if (memcmp(buf + sizeof(e), "0../x", 5) != 0)
        return __LINE__;
    uint32_t second = pos;
    if (pmsys_put_entry(buf, sizeof(buf), &pos, 7, 10, SYSFS_NODE_DIR, "ab", 2, 0, 0) != 0)
        return __LINE__;
    memcpy(&e, buf + second, sizeof(e));
    if (e.token != 10 || e.kind != SYSFS_NODE_DIR || e.name_len != 2 || e.target_len != 0)
        return __LINE__;
    if (pos != second + sizeof(e) + 2u)
        return __LINE__;
    return 0;
}

/* An entry that does not fit is not started: the position stays where it
 * was, so a LIST page holds whole entries only. */
static int test_put_entry_refuses_what_does_not_fit(void) {
    uint8_t buf[sizeof(wasmos_sysfs_entry_t) + 4u];
    uint32_t pos = 0;
    if (pmsys_put_entry(buf, sizeof(buf), &pos, 0, 1, SYSFS_NODE_LEAF, "name", 4, 0, 0) != 0)
        return __LINE__;
    if (pos != sizeof(buf))
        return __LINE__;
    if (pmsys_put_entry(buf, sizeof(buf), &pos, 0, 2, SYSFS_NODE_LEAF, "x", 1, 0, 0) != -1 ||
        pos != sizeof(buf))
        return __LINE__;
    pos = 0;
    if (pmsys_put_entry(buf, sizeof(buf), &pos, 0, 1, SYSFS_NODE_LEAF, "names", 5, 0, 0) != -1 ||
        pos != 0)
        return __LINE__;
    /* A position already past the end is refused, not wrapped. */
    pos = sizeof(buf) + 1u;
    if (pmsys_put_entry(buf, sizeof(buf), &pos, 0, 1, SYSFS_NODE_LEAF, "", 0, 0, 0) != -1)
        return __LINE__;
    return 0;
}

/* Each attribute has a file name, and nothing outside the enum does. */
static int test_attribute_names(void) {
    static const char* const service[] = {"pid", "endpoint", "classes"};
    static const char* const proc[] = {
        "name", "state", "runtime", "memory", "ipc", "ring", "host", "dispatches"};
    for (uint32_t i = 1; i < PMSYS_SERVICE_ATTR_COUNT; ++i) {
        if (!pmsys_service_attr_name(i) || strcmp(pmsys_service_attr_name(i), service[i - 1]) != 0)
            return __LINE__;
    }
    for (uint32_t i = 1; i < PMSYS_PROC_ATTR_COUNT; ++i) {
        if (!pmsys_proc_attr_name(i) || strcmp(pmsys_proc_attr_name(i), proc[i - 1]) != 0)
            return __LINE__;
    }
    if (pmsys_service_attr_name(0) || pmsys_service_attr_name(PMSYS_SERVICE_ATTR_COUNT))
        return __LINE__;
    if (pmsys_proc_attr_name(0) || pmsys_proc_attr_name(PMSYS_PROC_ATTR_COUNT))
        return __LINE__;
    return 0;
}

/* Values are one per line, newline-terminated; a line that does not fit is
 * not started, so a list is cut at its last whole line. */
static int test_value_lines(void) {
    char out[16];
    uint32_t pos = 0;
    if (pmsys_put_u64_line(out, sizeof(out), &pos, 0) != 0 || pos != 2 ||
        memcmp(out, "0\n", 2) != 0)
        return __LINE__;
    if (pmsys_put_u64_line(out, sizeof(out), &pos, 4294967296ull) != 0 || pos != 13 ||
        memcmp(out + 2, "4294967296\n", 11) != 0)
        return __LINE__;
    if (pmsys_put_line(out, sizeof(out), &pos, "abc", 3) != -1 || pos != 13)
        return __LINE__;
    if (pmsys_put_line(out, sizeof(out), &pos, "ab", 2) != 0 || pos != 16)
        return __LINE__;
    char digits[10];
    if (pmsys_u32_text(4294967295u, digits) != 10 || memcmp(digits, "4294967295", 10) != 0)
        return __LINE__;
    return 0;
}

/* process_state_t values read as the words proc/<pid>/state shows. */
static int test_state_names(void) {
    if (strcmp(pmsys_state_name(1), "ready") != 0 || strcmp(pmsys_state_name(2), "running") != 0 ||
        strcmp(pmsys_state_name(3), "blocked") != 0 || strcmp(pmsys_state_name(4), "zombie") != 0)
        return __LINE__;
    if (strcmp(pmsys_state_name(7), "starting") != 0)
        return __LINE__;
    if (strcmp(pmsys_state_name(0), "unknown") != 0 || strcmp(pmsys_state_name(99), "unknown") != 0)
        return __LINE__;
    return 0;
}

int main(void) {
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_token_round_trip),
        WASMOS_TEST_CASE(test_escape_name),
        WASMOS_TEST_CASE(test_escape_name_does_not_truncate),
        WASMOS_TEST_CASE(test_escape_name_longest),
        WASMOS_TEST_CASE(test_put_entry_packs_without_padding),
        WASMOS_TEST_CASE(test_put_entry_refuses_what_does_not_fit),
        WASMOS_TEST_CASE(test_attribute_names),
        WASMOS_TEST_CASE(test_value_lines),
        WASMOS_TEST_CASE(test_state_names),
    };
    const int groups = (int)(sizeof(cases) / sizeof(cases[0]));
    if (wasmos_test_run_all(cases, groups) != 0) {
        return 1;
    }
    printf("test_pm_sysfs_format: %d groups passed\n", groups);
    return 0;
}
