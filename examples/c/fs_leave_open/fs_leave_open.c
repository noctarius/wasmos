/* fs_leave_open - test fixture: open a file and exit with it still open.
 *
 * Usage: fs_leave_open <path> [count] [hold]
 *
 * Opens <path> for append `count` times (default 1), creating it if it does not
 * exist, and returns without calling fclose. libc does not close files at exit,
 * so the open files outlive the process on the backend that serves them until
 * fs-manager releases them on the process's hangup. tests/test_vfs_root_mount.py
 * leaves more files open, across a few processes, than a backend has open-file
 * slots to show that release happens.
 *
 * With `hold` it does not exit: it parks on its own endpoint with the files
 * still open, so a test can see them held (tests/test_lsof.py).
 *
 * Prints "fs-leave-open: left open" (or "fs-leave-open: holding") and exits 0,
 * or "fs-leave-open: open failed" and exits 1. */
#include "stdio.h"
#include "stdlib.h"
#include "string.h"
#include "wasmos/ipc.h"

int main(int argc, char** argv) {
    int count = 1;
    if (argc < 2) {
        puts("fs-leave-open: usage: fs_leave_open <path> [count] [hold]");
        return 1;
    }
    if (argc >= 3) {
        count = atoi(argv[2]);
    }
    for (int i = 0; i < count; ++i) {
        if (!fopen(argv[1], "a")) {
            puts("fs-leave-open: open failed");
            return 1;
        }
    }
    if (argc >= 4 && strcmp(argv[3], "hold") == 0) {
        int32_t endpoint = wasmos_ipc_create_endpoint();
        puts("fs-leave-open: holding");
        /* Nothing ever sends here: the receive parks the process for good. */
        wasmos_ipc_message_t ignored;
        while (endpoint >= 0) {
            (void)wasmos_ipc_recv_message(endpoint, &ignored);
        }
    }
    puts("fs-leave-open: left open");
    return 0;
}
