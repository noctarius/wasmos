/* libc_files - a fixed-layout main module whose link set is itself and libc.wlp
 * (docs/architecture/41-dynamic-libraries.md, "Consumers in Other Languages").
 * libc.wlp's file calls exchange their requests with fs-manager through the
 * event loop and request futures of the service runtime
 * (docs/architecture/14-libsys-and-service-runtime.md, "libc File Calls"),
 * which libc.wlp itself defines: the link set loads with no library beside it.
 *
 * It opens its own package, reads the 8-byte magic and closes it, printing
 * "libc_files: 8 WASMOSAP 0" (the bytes read, the magic, close's status).
 *
 * Regression: #810 */
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

#define PACKAGE "/examples/probes/libc_files.wap"

int main(void) {
    char magic[9] = {0};
    int fd = open(PACKAGE, O_RDONLY);
    if (fd < 0) {
        printf("libc_files: open %d\n", fd);
        return 1;
    }
    int got = (int)read(fd, magic, 8);
    int closed = close(fd);
    printf("libc_files: %d %s %d\n", got, magic, closed);
    return got == 8 && closed == 0 ? 0 : 1;
}
