/* mkdir.c - create directories.
 *
 *   mkdir [-p] <dir>...
 *
 * Without -p a directory is created in a parent that must already exist, and an
 * existing target is an error. With -p every missing ancestor is created and an
 * existing directory is not an error, so `mkdir -p /a/b/c` is idempotent and
 * needs no prior knowledge of which prefix is already there.
 *
 * The work is one FS_IPC_MKDIR_REQ per component via libc's mkdir(); this tool
 * adds only the argument parsing and the walk. fs-manager routes each component
 * independently, so a -p walk that crosses a mount point creates the rest of the
 * path inside the mounted filesystem rather than in the one covering it.
 */
#include <stdint.h>

#include "stdio.h"
#include "string.h"
#include "sys/stat.h"
#include "wasmos/api.h"
#include "wasmos/startup.h"

/* Longest single operand. fs-manager refuses a longer path than its own cwd
 * ceiling anyway, so a bigger buffer here would only defer the refusal. */
#define MKDIR_PATH_MAX 256

/* Exit codes. Distinct so a caller can tell a usage mistake from a filesystem
 * refusal; the packed reason from the FS is printed rather than returned,
 * because a process exit status is a byte and cannot carry one. */
#define MKDIR_EXIT_OK 0
#define MKDIR_EXIT_USAGE 1
#define MKDIR_EXIT_FAILED 2

static void usage(void) {
    puts("usage: mkdir [-p] <dir>...");
}

/* Whether `rc` from mkdir() means the directory is already there.
 *
 * For -p that is success: the point of the flag is that a prefix which already
 * exists is not an obstacle. Without it, it is the error the caller wants told. */
static int is_exists(int rc) {
    return rc == (int)WASMOS_ERR_FS_EXISTS;
}

static void report(const char* path, int rc) {
    printf("mkdir: %s: %s\n", path, wasmos_strerror((wasmos_error_code_t)rc));
}

/* Create every missing component of `path`, shallowest first.
 *
 * Each prefix is created in turn, so the walk needs no lookup: an existing
 * component answers EXISTS and is stepped over. A trailing slash is harmless
 * because the final component is created by the same step that would have
 * handled it.
 *
 * Returns 0 once the whole path exists, or the packed reason it does not. */
static int mkdir_parents(char* path) {
    uint32_t i = 0;

    /* Step over the whole leading RUN, not one slash: "//a" names the same
     * directory as "/a", and skipping only the first would leave the scan below
     * looking at a separator, cut the path to "/" and ask the FS to create the
     * root -- which it refuses, failing the walk. The root always exists and is
     * nobody's to create. */
    while (path[i] == '/') {
        i++;
    }
    for (;;) {
        char saved;
        int rc;

        /* Nothing left names a directory: an empty operand, or a path that was
         * only slashes, which is the root. */
        if (path[i] == '\0') {
            return 0;
        }
        while (path[i] != '\0' && path[i] != '/') {
            i++;
        }
        saved = path[i];
        path[i] = '\0';
        rc = mkdir(path, 0755);
        path[i] = saved;
        if (rc != 0 && !is_exists(rc)) {
            return rc;
        }
        if (saved == '\0') {
            return 0;
        }
        /* Step over the separator, and over a run of them: "//" names the same
         * directory as "/" and there is nothing between them to create. */
        while (path[i] == '/') {
            i++;
        }
    }
}

int main(int argc, char** argv) {
    int parents = 0;
    int operands = 0;
    int status = MKDIR_EXIT_OK;

    /* Flags first, then operands. Only -p is accepted, and it is accepted only
     * before the first operand, so a directory literally named "-p" stays
     * reachable as "./-p" rather than being silently taken for a flag. */
    for (int i = 1; i < argc; ++i) {
        char* path = argv[i];
        if (strlen(path) >= MKDIR_PATH_MAX) {
            /* Refuse rather than pass on: fs-manager would refuse it too, and
             * the remaining operands are still made. */
            puts("mkdir: path too long");
            status = MKDIR_EXIT_FAILED;
            continue;
        }
        if (operands == 0 && strcmp(path, "-p") == 0) {
            parents = 1;
            continue;
        }
        if (path[0] == '-' && path[1] != '\0') {
            printf("mkdir: unknown option: %s\n", path);
            usage();
            return MKDIR_EXIT_USAGE;
        }
        operands++;
        if (parents) {
            int rc = mkdir_parents(path);
            if (rc != 0) {
                report(path, rc);
                status = MKDIR_EXIT_FAILED;
            }
        } else {
            int rc = mkdir(path, 0755);
            if (rc != 0) {
                report(path, rc);
                status = MKDIR_EXIT_FAILED;
            }
        }
    }
    if (operands == 0) {
        usage();
        return MKDIR_EXIT_USAGE;
    }
    return status;
}
