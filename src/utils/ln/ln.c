/* ln.c - create symbolic links.
 *
 *   ln -s <target> <link>
 *
 * The target is stored verbatim and need not exist; a relative one is resolved
 * from the link's directory when the link is followed
 * (docs/architecture/18-filesystem-stack.md, "Symbolic Links"). The work is one
 * FS_IPC_SYMLINK_REQ via libc's symlink(); fs-manager routes it to the
 * filesystem holding <link>, which may refuse it -- FAT has no link type.
 *
 * Hard links are not offered: no filesystem here has more than one name per
 * file, so `ln` without -s is a usage error rather than a copy in disguise.
 */
#include "stdio.h"
#include "string.h"
#include "unistd.h"
#include "wasmos/api.h"

/* Exit codes. Distinct so a caller can tell a usage mistake from a filesystem
 * refusal; the packed reason is printed rather than returned, because a process
 * exit status is a byte and cannot carry one. */
#define LN_EXIT_OK 0
#define LN_EXIT_USAGE 1
#define LN_EXIT_FAILED 2

static void usage(void) {
    puts("usage: ln -s <target> <link>");
}

int main(int argc, char** argv) {
    int rc;

    if (argc != 4 || strcmp(argv[1], "-s") != 0) {
        usage();
        return LN_EXIT_USAGE;
    }
    rc = symlink(argv[2], argv[3]);
    if (rc != 0) {
        printf("ln: %s: %s\n", argv[3], wasmos_strerror((wasmos_error_code_t)rc));
        return LN_EXIT_FAILED;
    }
    return LN_EXIT_OK;
}
