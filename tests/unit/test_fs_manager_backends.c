/* test_fs_manager_backends.c — backend-table decisions for the FS manager
 * (fs_manager_backends.h): what the filesystem serving a mount is called,
 * which backend serves paths that name no mount, and what a mount's files
 * under /sys/mounts read.
 *
 * src/services/fs_manager/fs_manager_backends.c is the only source linked in:
 * both decisions are pure functions of the registration table, so the table is
 * built per case here and nothing is stubbed.
 *
 * The cases report through assert(), not through a failure counter: the first
 * failure aborts the process, and main() prints "ok" only if every case ran to
 * completion. The suite is compiled without -DNDEBUG, which those asserts
 * depend on.
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "test_shuffle.h"

#include "fs_manager_backends.h"
#include "wasmos_driver_abi.h"

/* One registered backend. `kind` is FSMGR_BACKEND_BLOCK for every block-backed
 * backend regardless of filesystem, which is the distinction these cases turn
 * on: it is `fs_type` that says which filesystem is mounted. */
static fs_backend_t make_backend(uint8_t slot, uint8_t kind, uint32_t fs_type,
                                 const char* mount_path) {
    fs_backend_t backend;
    memset(&backend, 0, sizeof(backend));
    backend.in_use = 1;
    backend.slot = slot;
    backend.kind = kind;
    backend.fs_type = fs_type;
    backend.endpoint = 100 + (int32_t)slot;
    snprintf(backend.mount_path, sizeof(backend.mount_path), "%s", mount_path);
    return backend;
}

/* Regression: 2026-08-30-fsmgr-backend-identity — every block-backed backend
 * registers as FSMGR_BACKEND_BLOCK, and `mount` derived its filesystem label
 * from that value, so both WFS mounts were reported as fs-fat. The label was
 * the visible half of a backend table that carried no filesystem identity at
 * all. */
static void test_wfs_backend_is_not_named_fat(void) {
    fs_backend_t wfs = make_backend(2, FSMGR_BACKEND_BLOCK, FS_TYPE_WFS, "wfs");
    const char* name = fsmgr_backend_fs_name(&wfs);
    assert(strcmp(name, "fs-wfs") == 0);
}

static void test_fat_backend_is_named_fat(void) {
    fs_backend_t fat = make_backend(0, FSMGR_BACKEND_BLOCK, FS_TYPE_FAT, "boot");
    assert(strcmp(fsmgr_backend_fs_name(&fat), "fs-fat") == 0);
}

static void test_init_backend_is_named_init(void) {
    fs_backend_t init = make_backend(0, FSMGR_BACKEND_PSEUDO, FS_TYPE_INITFS, "init");
    assert(strcmp(fsmgr_backend_fs_name(&init), "fs-init") == 0);
}

/* sysfs is a pseudo-filesystem named from its own row (abi/constants.yaml
 * FS_TYPE_SYSFS), so `mount` tells it apart from the tmpfs beside it. */
static void test_sysfs_backend_is_named_sysfs(void) {
    fs_backend_t sysfs = make_backend(0, FSMGR_BACKEND_PSEUDO, FS_TYPE_SYSFS, "sys");
    assert(strcmp(fsmgr_backend_fs_name(&sysfs), "fs-sysfs") == 0);
}

/* A pseudo-filesystem is named from its reported type like any other, so no
 * call site carries a branch for one. Naming initfs from its `kind` instead
 * worked only because initfs was the single pseudo-filesystem; tmpfs and sysfs
 * would each have needed another case. These two cases cross kind and fs_type
 * deliberately: a backend is named by WHAT IT SERVES, and `kind` must not
 * influence the answer in either direction. */
static void test_name_comes_from_fs_type_not_kind(void) {
    fs_backend_t initfs_kind_boot = make_backend(0, FSMGR_BACKEND_BLOCK, FS_TYPE_INITFS, "init");
    fs_backend_t wfs_kind_init = make_backend(1, FSMGR_BACKEND_PSEUDO, FS_TYPE_WFS, "wfs");
    assert(strcmp(fsmgr_backend_fs_name(&initfs_kind_boot), "fs-init") == 0);
    assert(strcmp(fsmgr_backend_fs_name(&wfs_kind_init), "fs-wfs") == 0);
}

/* An unrecognised type is the only miss, and it is a miss for a block-backed
 * and a non-block-backed backend alike. */
static void test_unknown_type_is_a_miss_for_any_kind(void) {
    fs_backend_t pseudo_kind = make_backend(0, FSMGR_BACKEND_PSEUDO, FS_TYPE_UNKNOWN, "init");
    assert(strcmp(fsmgr_backend_fs_name(&pseudo_kind), "fs") == 0);
}

/* A backend that reports no filesystem type is named generically rather than
 * being guessed at: naming it after a filesystem it may not be is what this
 * suite exists to prevent. */
static void test_unknown_fs_type_is_named_generically(void) {
    fs_backend_t unknown = make_backend(3, FSMGR_BACKEND_BLOCK, FS_TYPE_UNKNOWN, "fs");
    assert(strcmp(fsmgr_backend_fs_name(&unknown), "fs") == 0);
}

static void test_null_backend_is_named_generically(void) {
    assert(fsmgr_backend_fs_name(0) != 0);
    assert(strcmp(fsmgr_backend_fs_name(0), "fs") == 0);
}

/* Two mounts differing only in filesystem must not be reported identically:
 * this is the case the boot log showed, where /boot and /wfs both read fs-fat. */
static void test_two_block_backends_are_distinguished(void) {
    fs_backend_t backends[2];
    backends[0] = make_backend(0, FSMGR_BACKEND_BLOCK, FS_TYPE_FAT, "boot");
    backends[1] = make_backend(1, FSMGR_BACKEND_BLOCK, FS_TYPE_WFS, "wfs");
    assert(strcmp(fsmgr_backend_fs_name(&backends[0]), fsmgr_backend_fs_name(&backends[1])) != 0);
}

/* Regression: 2026-08-31-fsmgr-root-mount-name — the emptiness test on a
 * reported mount ran BEFORE the leading '/' was stripped, so a backend naming
 * "/" was registered with an EMPTY mount name and was unreachable by any path.
 * A mount is a PATH now and "/" is the root filesystem, so the case is inverted:
 * "/" must be ACCEPTED, and what must be refused is a report naming nothing. */
static void test_reported_root_is_the_root_mount(void) {
    char out[FSMGR_MOUNT_PATH_MAX];
    assert(fsmgr_mount_path_from_reported("/", out, sizeof(out)) == 1);
    assert(strcmp(out, "/") == 0);
    /* However many slashes it carried. */
    assert(fsmgr_mount_path_from_reported("///", out, sizeof(out)) == 1);
    assert(strcmp(out, "/") == 0);
}

/* A backend MUST name its mount: there is no default on the fs-manager side. */
static void test_reported_empty_is_not_a_mount(void) {
    char out[FSMGR_MOUNT_PATH_MAX];
    memset(out, 'x', sizeof(out));
    assert(fsmgr_mount_path_from_reported("", out, sizeof(out)) == 0);
    assert(out[0] == '\0');
}

/* Both spellings are live in the tree -- fs_init reports "init" while a
 * rule-spawned fs_wfs reports "/wfs" from ENV{MOUNT} -- so a leading slash is
 * ensured rather than required, and the two are one mount. */
static void test_leading_slash_is_ensured_and_case_folded(void) {
    char out[FSMGR_MOUNT_PATH_MAX];
    assert(fsmgr_mount_path_from_reported("boot", out, sizeof(out)) == 1);
    assert(strcmp(out, "/boot") == 0);
    assert(fsmgr_mount_path_from_reported("/Boot", out, sizeof(out)) == 1);
    assert(strcmp(out, "/boot") == 0);
    assert(fsmgr_mount_path_from_reported("//BOOT", out, sizeof(out)) == 1);
    assert(strcmp(out, "/boot") == 0);
}

/* A trailing slash names the same mount, so it is dropped rather than making a
 * second one that routing would rank differently. */
static void test_trailing_slash_is_dropped(void) {
    char out[FSMGR_MOUNT_PATH_MAX];
    assert(fsmgr_mount_path_from_reported("/boot/", out, sizeof(out)) == 1);
    assert(strcmp(out, "/boot") == 0);
    assert(fsmgr_mount_path_from_reported("mnt/usb//", out, sizeof(out)) == 1);
    assert(strcmp(out, "/mnt/usb") == 0);
}

/* A mount at depth is the point of holding a path rather than a name. */
static void test_a_mount_at_depth_is_a_path(void) {
    char out[FSMGR_MOUNT_PATH_MAX];
    assert(fsmgr_mount_path_from_reported("/mnt/usb", out, sizeof(out)) == 1);
    assert(strcmp(out, "/mnt/usb") == 0);
}

/* A relative component makes a mount path nothing can route to: routing compares
 * a mount against an already-canonical request, so "." and ".." would never
 * match and the backend would be unreachable while still holding a slot. */
static void test_relative_components_are_refused(void) {
    char out[FSMGR_MOUNT_PATH_MAX];
    assert(fsmgr_mount_path_from_reported("/mnt/./usb", out, sizeof(out)) == 0);
    assert(out[0] == '\0');
    assert(fsmgr_mount_path_from_reported("/mnt/../usb", out, sizeof(out)) == 0);
    assert(fsmgr_mount_path_from_reported("/mnt/..", out, sizeof(out)) == 0);
    assert(fsmgr_mount_path_from_reported("/.", out, sizeof(out)) == 0);
    /* A dot INSIDE a name is ordinary. */
    assert(fsmgr_mount_path_from_reported("/my.mount", out, sizeof(out)) == 1);
    assert(strcmp(out, "/my.mount") == 0);
}

/* A path that does not fit is refused rather than truncated: a shortened mount
 * path is a different mount, and routing would then hand it other mounts' paths. */
static void test_overlong_path_is_refused_not_truncated(void) {
    char out[8];
    assert(fsmgr_mount_path_from_reported("/averylongmountpath", out, sizeof(out)) == 0);
    assert(out[0] == '\0');
    /* Exactly filling the buffer still works: "/abcdef" is 7 plus a NUL. */
    assert(fsmgr_mount_path_from_reported("abcdef", out, sizeof(out)) == 1);
    assert(strcmp(out, "/abcdef") == 0);
}

/* Regression: 2026-08-31-mount-path-interior-slashes — the report was copied
 * verbatim after the leading slash, so an interior run survived into the stored
 * mount. Request paths are canonicalized by fsmgr_cwd_join, which collapses runs,
 * so a mount held as "/mnt//usb" could never be string-matched by "/mnt/usb": it
 * was unreachable by any path while still holding one of the FS_BACKEND_CAP
 * slots. Canonical has to mean canonical throughout, not just at the ends. */
static void test_interior_slash_runs_are_collapsed(void) {
    char out[FSMGR_MOUNT_PATH_MAX];
    assert(fsmgr_mount_path_from_reported("/mnt//usb", out, sizeof(out)) == 1);
    assert(strcmp(out, "/mnt/usb") == 0);
    assert(fsmgr_mount_path_from_reported("//a///b//", out, sizeof(out)) == 1);
    assert(strcmp(out, "/a/b") == 0);
    assert(fsmgr_mount_path_from_reported("mnt//usb//deep", out, sizeof(out)) == 1);
    assert(strcmp(out, "/mnt/usb/deep") == 0);
}

/* A refusal leaves `out` EMPTY, which is what the header promises: a caller that
 * ignores the return then reads an empty string rather than whatever was in the
 * buffer before. The argument checks refused without clearing it. */
static void test_a_refusal_always_leaves_out_empty(void) {
    char out[FSMGR_MOUNT_PATH_MAX];

    memset(out, 'x', sizeof(out));
    out[sizeof(out) - 1u] = '\0';
    assert(fsmgr_mount_path_from_reported("/boot", out, 2u) == 0);
    assert(out[0] == '\0');

    memset(out, 'x', sizeof(out));
    out[sizeof(out) - 1u] = '\0';
    assert(fsmgr_mount_path_from_reported(0, out, sizeof(out)) == 0);
    assert(out[0] == '\0');
}

static void test_degenerate_out_capacity_is_refused(void) {
    char out[2];
    assert(fsmgr_mount_path_from_reported("/", out, sizeof(out)) == 0);
    assert(fsmgr_mount_path_from_reported("/", out, 0) == 0);
}

/* /sys/mounts/<n>: each attribute is one newline-terminated line rendered from
 * the backend record (docs/architecture/40-sysfs.md, "Values"). */
static void test_a_mount_renders_each_attribute_from_its_record(void) {
    char out[64];
    fs_backend_t wfs = make_backend(1, FSMGR_BACKEND_BLOCK, FS_TYPE_WFS, "/wfs");
    snprintf(wfs.source_id, sizeof(wfs.source_id), "%s", "block:vblk0p2");
    wfs.pid = 42;
    assert(fsmgr_backend_render(&wfs, FSMGR_SYSFS_PATH, out, sizeof(out)) == 5);
    assert(strcmp(out, "/wfs\n") == 0);
    assert(fsmgr_backend_render(&wfs, FSMGR_SYSFS_TYPE, out, sizeof(out)) == 7);
    assert(strcmp(out, "fs-wfs\n") == 0);
    assert(fsmgr_backend_render(&wfs, FSMGR_SYSFS_SOURCE, out, sizeof(out)) == 14);
    assert(strcmp(out, "block:vblk0p2\n") == 0);
    assert(fsmgr_backend_render(&wfs, FSMGR_SYSFS_BACKEND_PID, out, sizeof(out)) == 3);
    assert(strcmp(out, "42\n") == 0);
}

/* A filesystem with no device reads an empty line, not a placeholder. */
static void test_a_mount_without_a_device_renders_an_empty_source(void) {
    char out[16];
    fs_backend_t tmp = make_backend(0, FSMGR_BACKEND_PSEUDO, FS_TYPE_TMPFS, "/tmp");
    assert(fsmgr_backend_render(&tmp, FSMGR_SYSFS_SOURCE, out, sizeof(out)) == 1);
    assert(strcmp(out, "\n") == 0);
}

/* A value that does not fit is refused, never cut; an attribute the table
 * does not name is a node that is gone. */
static void test_a_mount_value_that_does_not_fit_is_refused(void) {
    char out[5];
    fs_backend_t boot = make_backend(0, FSMGR_BACKEND_BLOCK, FS_TYPE_FAT, "/boot");
    assert(fsmgr_backend_render(&boot, FSMGR_SYSFS_PATH, out, sizeof(out)) ==
           WASMOS_ERR_SYSFS_BAD_REQUEST);
    assert(fsmgr_backend_render(&boot, 0u, out, sizeof(out)) == WASMOS_ERR_SYSFS_NODE_GONE);
    assert(fsmgr_backend_render(&boot, FSMGR_SYSFS_ATTR_COUNT + 1u, out, sizeof(out)) ==
           WASMOS_ERR_SYSFS_NODE_GONE);
}

static void test_each_mount_attribute_has_a_file_name(void) {
    assert(strcmp(fsmgr_sysfs_attr_name(FSMGR_SYSFS_PATH), "path") == 0);
    assert(strcmp(fsmgr_sysfs_attr_name(FSMGR_SYSFS_BACKEND_PID), "backend_pid") == 0);
    assert(fsmgr_sysfs_attr_name(0u) == 0);
    assert(fsmgr_sysfs_attr_name(FSMGR_SYSFS_ATTR_COUNT + 1u) == 0);
}

int main(void) {
    /* Randomized order: a case that leaks state must not be able to make its
     * neighbour pass. Replay a failure with WASMOS_TEST_SEED. */
    static const wasmos_test_void_case_t cases[] = {
        WASMOS_TEST_CASE(test_wfs_backend_is_not_named_fat),
        WASMOS_TEST_CASE(test_fat_backend_is_named_fat),
        WASMOS_TEST_CASE(test_init_backend_is_named_init),
        WASMOS_TEST_CASE(test_sysfs_backend_is_named_sysfs),
        WASMOS_TEST_CASE(test_name_comes_from_fs_type_not_kind),
        WASMOS_TEST_CASE(test_unknown_type_is_a_miss_for_any_kind),
        WASMOS_TEST_CASE(test_unknown_fs_type_is_named_generically),
        WASMOS_TEST_CASE(test_null_backend_is_named_generically),
        WASMOS_TEST_CASE(test_two_block_backends_are_distinguished),
        WASMOS_TEST_CASE(test_reported_root_is_the_root_mount),
        WASMOS_TEST_CASE(test_reported_empty_is_not_a_mount),
        WASMOS_TEST_CASE(test_leading_slash_is_ensured_and_case_folded),
        WASMOS_TEST_CASE(test_trailing_slash_is_dropped),
        WASMOS_TEST_CASE(test_a_mount_at_depth_is_a_path),
        WASMOS_TEST_CASE(test_relative_components_are_refused),
        WASMOS_TEST_CASE(test_overlong_path_is_refused_not_truncated),
        WASMOS_TEST_CASE(test_interior_slash_runs_are_collapsed),
        WASMOS_TEST_CASE(test_a_refusal_always_leaves_out_empty),
        WASMOS_TEST_CASE(test_degenerate_out_capacity_is_refused),
        WASMOS_TEST_CASE(test_a_mount_renders_each_attribute_from_its_record),
        WASMOS_TEST_CASE(test_a_mount_without_a_device_renders_an_empty_source),
        WASMOS_TEST_CASE(test_a_mount_value_that_does_not_fit_is_refused),
        WASMOS_TEST_CASE(test_each_mount_attribute_has_a_file_name),
    };
    (void)wasmos_test_run_all_void(cases, (int)(sizeof(cases) / sizeof(cases[0])));
    printf("test_fs_manager_backends: ok\n");
    return 0;
}
