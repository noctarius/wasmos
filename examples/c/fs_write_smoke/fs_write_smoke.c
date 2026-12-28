/* fs_write_smoke - write-side POSIX file API tutorial and regression check.
 *
 * The mutating counterpart to fs_open_smoke. Everything goes through plain libc
 * calls, in both flavours: the descriptor API (open/read/write/close, plus
 * mkdir/rmdir/unlink) and the stream API (fopen/fwrite/fread/fclose).
 *
 * Covered: O_CREAT of a new empty file, a 1 KiB write that forces the file to
 * grow across clusters, a 12 KiB write and read in one call each on /user
 * (larger than a channel record, so fs-manager hands the backend the client's
 * buffer as an input target, docs/architecture/33-completion-ports.md), a
 * 4000-byte write and read in one call each on /user (within a channel record,
 * so fs-manager carries the bytes in the record itself; Regression: #1180,
 * where such a write overran fs-manager's record scratch), directory
 * create/remove including the requirement that
 * rmdir refuse a non-empty directory, stream write then "ab" append then
 * read-back, O_TRUNC replacing contents, O_APPEND extending them, and stat
 * reporting the new size at each step.
 *
 * Prints "fs-write-smoke: ok" and exits 0, or a step-specific line and 1.
 *
 * Preconditions and side effects: /boot/write_smoke.txt must exist with the
 * exact original contents this app compares against. The app rewrites that file
 * during the run and restores it before exiting, so a failure part-way leaves
 * it modified and the next run reports "original mismatch". It also leaves
 * /boot/create.txt and /boot/stdio.txt behind — create.txt is deliberately not
 * deleted, see the note at the recreate step. The large step needs /user
 * mounted writable and removes the file it writes there. */
#include "fcntl.h"
#include "stdio.h"
#include "string.h"
#include "sys/stat.h"
#include "unistd.h"

/* Position-dependent, so a write that lands shifted or short fails rather than
 * matching. */
static char large_pattern(size_t i) {
    return (char)(0x20u + ((i * 13u + i / 4096u) % 0x5Fu));
}

int main(int argc, char** argv) {
    static char grow_pattern[1024];
    static char large[12288];
    static char large_back[sizeof(large)];
    static char record[4000];
    static char record_back[sizeof(record)];
    static const char stdio_initial[] = "STDIO-WRITE\n";
    static const char stdio_append[] = "APPEND\n";
    static const char stdio_expected[] = "STDIO-WRITE\nAPPEND\n";
    static const char original[] = "WASMOS-WRITE-SMOKE-ORIGINAL\n";
    static const char append_suffix[] = "APPEND\n";
    static const char appended[] = "WASMOS-WRITE-SMOKE-ORIGINAL\nAPPEND\n";
    static const char updated[] = "TRUNCATED\n";
    char buffer[sizeof(grow_pattern)];
    FILE* stream;
    struct stat st;
    int fd;
    ssize_t rc;

    (void)argc;
    (void)argv;

    fd = open("/boot/write_smoke.txt", O_RDONLY);
    if (fd < 0) {
        puts("fs-write-smoke: open read failed");
        return 1;
    }
    rc = read(fd, buffer, sizeof(buffer));
    close(fd);
    if (rc != (ssize_t)(sizeof(original) - 1u) ||
        memcmp(buffer, original, sizeof(original) - 1u) != 0) {
        puts("fs-write-smoke: original mismatch");
        return 1;
    }

    fd = open("/boot/create.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        puts("fs-write-smoke: create open failed");
        return 1;
    }
    close(fd);
    if (stat("/boot/create.txt", &st) != 0 || st.st_size != 0) {
        puts("fs-write-smoke: create stat failed");
        return 1;
    }
    fd = open("/boot/create.txt", O_RDONLY);
    if (fd < 0) {
        puts("fs-write-smoke: create reopen failed");
        return 1;
    }
    rc = read(fd, buffer, sizeof(buffer));
    close(fd);
    if (rc != 0) {
        puts("fs-write-smoke: create verify failed");
        return 1;
    }
    for (size_t i = 0; i < sizeof(grow_pattern); ++i) {
        grow_pattern[i] = (char)('A' + (i % 23u));
    }
    fd = open("/boot/create.txt", O_WRONLY | O_TRUNC);
    if (fd < 0) {
        puts("fs-write-smoke: grow open failed");
        return 1;
    }
    rc = write(fd, grow_pattern, sizeof(grow_pattern));
    close(fd);
    if (rc != (ssize_t)sizeof(grow_pattern)) {
        puts("fs-write-smoke: grow write failed");
        return 1;
    }
    if (stat("/boot/create.txt", &st) != 0 || st.st_size != (off_t)sizeof(grow_pattern)) {
        puts("fs-write-smoke: grow stat failed");
        return 1;
    }
    fd = open("/boot/create.txt", O_RDONLY);
    if (fd < 0) {
        puts("fs-write-smoke: grow reopen failed");
        return 1;
    }
    rc = read(fd, buffer, sizeof(buffer));
    close(fd);
    if (rc != (ssize_t)sizeof(grow_pattern) ||
        memcmp(buffer, grow_pattern, sizeof(grow_pattern)) != 0) {
        puts("fs-write-smoke: grow verify failed");
        return 1;
    }
    /* The large step runs on /user, a FAT image, not on the /boot ESP:
     * TODO(#1161): CI's QEMU 8.2 vvfat returns wrong bytes for a /boot file
     * written in clusters that are not contiguous, so a mismatch there could
     * not be told from an fs-fat fault. */
    for (size_t i = 0; i < sizeof(large); ++i) {
        large[i] = large_pattern(i);
    }
    fd = open("/user/fws_large.bin", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        puts("fs-write-smoke: large open failed");
        return 1;
    }
    rc = write(fd, large, sizeof(large));
    close(fd);
    if (rc != (ssize_t)sizeof(large)) {
        puts("fs-write-smoke: large write failed");
        return 1;
    }
    if (stat("/user/fws_large.bin", &st) != 0 || st.st_size != (off_t)sizeof(large)) {
        puts("fs-write-smoke: large stat failed");
        return 1;
    }
    fd = open("/user/fws_large.bin", O_RDONLY);
    if (fd < 0) {
        puts("fs-write-smoke: large reopen failed");
        return 1;
    }
    memset(large_back, 0, sizeof(large_back));
    rc = read(fd, large_back, sizeof(large_back));
    close(fd);
    if (rc != (ssize_t)sizeof(large) || memcmp(large_back, large, sizeof(large)) != 0) {
        size_t at = 0;
        while (at < sizeof(large) && large_back[at] == large[at]) {
            ++at;
        }
        printf("fs-write-smoke: large verify failed (read %ld, first difference at %ld)\n",
               (long)rc,
               (long)at);
        return 1;
    }
    if (unlink("/user/fws_large.bin") != 0) {
        puts("fs-write-smoke: large unlink failed");
        return 1;
    }
    /* Regression: #1180. 16 + 4000 bytes fit one backend channel record
     * (FSMGR_LINK_MAX_REQUEST, 4064), so fs-manager copies the bytes into the
     * record rather than handing the backend this buffer. That copy overran a
     * 2064-byte scratch and overwrote fs-manager's client table, so the
     * requests after it failed. */
    for (size_t i = 0; i < sizeof(record); ++i) {
        record[i] = large_pattern(i + 7u);
    }
    fd = open("/user/fws_record.bin", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        puts("fs-write-smoke: record open failed");
        return 1;
    }
    rc = write(fd, record, sizeof(record));
    close(fd);
    if (rc != (ssize_t)sizeof(record)) {
        puts("fs-write-smoke: record write failed");
        return 1;
    }
    fd = open("/user/fws_record.bin", O_RDONLY);
    if (fd < 0) {
        puts("fs-write-smoke: record reopen failed");
        return 1;
    }
    rc = read(fd, record_back, sizeof(record_back));
    close(fd);
    if (rc != (ssize_t)sizeof(record) || memcmp(record_back, record, sizeof(record)) != 0) {
        puts("fs-write-smoke: record verify failed");
        return 1;
    }
    if (unlink("/user/fws_record.bin") != 0) {
        puts("fs-write-smoke: record unlink failed");
        return 1;
    }
    /* Clear anything a previous run left behind, so mkdir below is verifying
     * that creation works rather than that this is the first run on this
     * filesystem. Without it the test passes exactly once per ESP and fails on
     * every later run with "mkdir failed" -- which reads as an FS regression and
     * looks intermittent, because CI gets a fresh ESP each time while a
     * developer's tree keeps the directory forever. Failures here are ignored on
     * purpose: not existing is the normal case. */
    (void)unlink("/boot/create_dir/nested.txt");
    (void)rmdir("/boot/create_dir");
    if (mkdir("/boot/create_dir", 0) != 0) {
        puts("fs-write-smoke: mkdir failed");
        return 1;
    }
    if (stat("/boot/create_dir", &st) != 0 || (st.st_mode & S_IFMT) != S_IFDIR) {
        puts("fs-write-smoke: mkdir stat failed");
        return 1;
    }
    fd = open("/boot/create_dir/nested.txt", O_WRONLY | O_CREAT | O_TRUNC);
    if (fd < 0) {
        puts("fs-write-smoke: nested create failed");
        return 1;
    }
    close(fd);
    if (rmdir("/boot/create_dir") == 0) {
        puts("fs-write-smoke: non-empty rmdir passed");
        return 1;
    }
    if (unlink("/boot/create_dir/nested.txt") != 0) {
        puts("fs-write-smoke: nested unlink failed");
        return 1;
    }
    if (rmdir("/boot/create_dir") != 0) {
        puts("fs-write-smoke: rmdir failed");
        return 1;
    }
    if (stat("/boot/create_dir", &st) == 0) {
        puts("fs-write-smoke: rmdir stat failed");
        return 1;
    }
    /* Keep /create.txt for subsequent truncate/write checks; deleting this
     * grown file can trip QEMU vvfat host assertions on some versions. */
    fd = open("/boot/create.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        puts("fs-write-smoke: recreate open failed");
        return 1;
    }
    close(fd);
    stream = fopen("/boot/stdio.txt", "wb");
    if (!stream) {
        puts("fs-write-smoke: stdio write open failed");
        return 1;
    }
    if (fwrite(stdio_initial, 1u, sizeof(stdio_initial) - 1u, stream) !=
            sizeof(stdio_initial) - 1u ||
        fclose(stream) != 0) {
        puts("fs-write-smoke: stdio write failed");
        return 1;
    }
    stream = fopen("/boot/stdio.txt", "ab");
    if (!stream) {
        puts("fs-write-smoke: stdio append open failed");
        return 1;
    }
    if (fwrite(stdio_append, 1u, sizeof(stdio_append) - 1u, stream) != sizeof(stdio_append) - 1u ||
        fclose(stream) != 0) {
        puts("fs-write-smoke: stdio append failed");
        return 1;
    }
    stream = fopen("/boot/stdio.txt", "rb");
    if (!stream) {
        puts("fs-write-smoke: stdio read open failed");
        return 1;
    }
    if (fread(buffer, 1u, sizeof(stdio_expected) - 1u, stream) != sizeof(stdio_expected) - 1u ||
        fclose(stream) != 0 || memcmp(buffer, stdio_expected, sizeof(stdio_expected) - 1u) != 0) {
        puts("fs-write-smoke: stdio verify failed");
        return 1;
    }

    fd = open("/boot/write_smoke.txt", O_WRONLY | O_TRUNC);
    if (fd < 0) {
        puts("fs-write-smoke: open write failed");
        return 1;
    }
    rc = write(fd, updated, sizeof(updated) - 1u);
    close(fd);
    if (rc != (ssize_t)(sizeof(updated) - 1u)) {
        puts("fs-write-smoke: write failed");
        return 1;
    }
    if (stat("/boot/write_smoke.txt", &st) != 0 || st.st_size != (off_t)(sizeof(updated) - 1u)) {
        puts("fs-write-smoke: truncate stat failed");
        return 1;
    }

    fd = open("/boot/write_smoke.txt", O_RDONLY);
    if (fd < 0) {
        puts("fs-write-smoke: reopen failed");
        return 1;
    }
    rc = read(fd, buffer, sizeof(buffer));
    close(fd);
    if (rc != (ssize_t)(sizeof(updated) - 1u) ||
        memcmp(buffer, updated, sizeof(updated) - 1u) != 0) {
        puts("fs-write-smoke: verify failed");
        return 1;
    }

    fd = open("/boot/write_smoke.txt", O_WRONLY | O_TRUNC);
    if (fd < 0) {
        puts("fs-write-smoke: reopen write failed");
        return 1;
    }
    rc = write(fd, original, sizeof(original) - 1u);
    close(fd);
    if (rc != (ssize_t)(sizeof(original) - 1u)) {
        puts("fs-write-smoke: restore failed");
        return 1;
    }

    fd = open("/boot/write_smoke.txt", O_WRONLY | O_APPEND);
    if (fd < 0) {
        puts("fs-write-smoke: append open failed");
        return 1;
    }
    rc = write(fd, append_suffix, sizeof(append_suffix) - 1u);
    close(fd);
    if (rc != (ssize_t)(sizeof(append_suffix) - 1u)) {
        puts("fs-write-smoke: append failed");
        return 1;
    }
    if (stat("/boot/write_smoke.txt", &st) != 0 || st.st_size != (off_t)(sizeof(appended) - 1u)) {
        puts("fs-write-smoke: append stat failed");
        return 1;
    }

    fd = open("/boot/write_smoke.txt", O_RDONLY);
    if (fd < 0) {
        puts("fs-write-smoke: append reopen failed");
        return 1;
    }
    rc = read(fd, buffer, sizeof(buffer));
    close(fd);
    if (rc != (ssize_t)(sizeof(appended) - 1u) ||
        memcmp(buffer, appended, sizeof(appended) - 1u) != 0) {
        puts("fs-write-smoke: append verify failed");
        return 1;
    }

    fd = open("/boot/write_smoke.txt", O_WRONLY | O_TRUNC);
    if (fd < 0) {
        puts("fs-write-smoke: final restore open failed");
        return 1;
    }
    rc = write(fd, original, sizeof(original) - 1u);
    close(fd);
    if (rc != (ssize_t)(sizeof(original) - 1u)) {
        puts("fs-write-smoke: final restore failed");
        return 1;
    }

    fd = open("/boot/write_smoke.txt", O_RDONLY);
    if (fd < 0) {
        puts("fs-write-smoke: final reopen failed");
        return 1;
    }
    rc = read(fd, buffer, sizeof(buffer));
    close(fd);
    if (rc != (ssize_t)(sizeof(original) - 1u) ||
        memcmp(buffer, original, sizeof(original) - 1u) != 0) {
        puts("fs-write-smoke: final verify failed");
        return 1;
    }

    puts("fs-write-smoke: ok");
    return 0;
}
