/* test_libc_fs_chan.c - libc's file calls (src/libc/src/unistd.c) against an
 * fs-manager whose message queue is full, over the simulated kernel of
 * chan_sim.c (stub: fs_chan_host.c).
 *
 * unistd.c is compiled on the host with its POSIX names renamed (-Dopen=
 * libc_open ...; tests/unit/BUILD.py), so the harness keeps the host's own.
 * The stub fs-manager serves the fs protocol on completion channels and
 * refuses every plain-IPC send with WASMOS_FULL. Each case runs in a child
 * process, because libc's file client (its endpoint, its loop and the loop's
 * channel) lives as long as the process does.
 *
 * Regression: #1062 -- libc's file calls sent each request as a message into
 * fs-manager's IPC queue. A full queue refused it with WASMOS_FULL, which has
 * no event for room, so the call yielded and sent it again, up to a fixed
 * limit, and then failed. The calls submit to
 * libc's fs channel (docs/architecture/33-completion-ports.md, "First User:
 * fs-manager"), where nothing is refused: every call here completes with no
 * plain-IPC send and no yield, at every result size (inline, a slice of the
 * result buffer, libc's attached I/O buffer) and for writes inline and from
 * the attached buffer. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>

#include "fcntl.h"
#include "fs_chan_host.h"
#include "sys/stat.h"
#include "unistd.h"
#include "wasmos_driver_abi.h"

/* The host's, which WASMOS libc's <unistd.h> does not declare. */
int fork(void);
void _exit(int status) __attribute__((noreturn));

static int g_failures;
static int g_checks;

/* libc's file client lives as long as its process and has no teardown. */
const char* __asan_default_options(void);  // NOLINT(bugprone-reserved-identifier): ASan's hook
const char* __asan_default_options(void) { // NOLINT(bugprone-reserved-identifier)
    return "detect_leaks=0";
}

#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        g_checks++;                                                                                \
        if (!(cond)) {                                                                             \
            g_failures++;                                                                          \
            printf("  [FAIL] %s (%s:%d)\n", (msg), __FILE__, __LINE__);                            \
        }                                                                                          \
    } while (0)

static uint8_t g_content[200 * 1024];
static uint8_t g_got[200 * 1024];

static void fill(uint32_t n) {
    for (uint32_t i = 0; i < n; ++i) {
        g_content[i] = (uint8_t)(i * 7u + (i >> 8));
    }
}

/* Open "/data" of `size` bytes, read it with one read() of `size` bytes, and
 * close it: every step succeeds, the bytes are the file's, and nothing was
 * sent as plain IPC or yielded for. */
static void read_case(uint32_t size) {
    fsh_reset();
    fill(size);
    fsh_file_set("/data", g_content, size);
    memset(g_got, 0, sizeof(g_got));
    int fd = libc_open("/data", O_RDONLY);
    CHECK(fd > 0, "the open completes");
    ssize_t got = libc_read(fd, g_got, size);
    CHECK(got == (ssize_t)size, "the read returns the whole file");
    CHECK(memcmp(g_got, g_content, size) == 0, "the bytes are the file's");
    CHECK(libc_read(fd, g_got, size) == 0, "the next read is the end of the file");
    CHECK(libc_close(fd) == 0, "the close completes");
    CHECK(g_fsh_plain_sends == 0, "nothing went to fs-manager's full queue");
    CHECK(g_fsh_yields == 0, "nothing was yielded for");
}

/* A read whose result rides inline in the completion slot. */
static void test_a_small_read_completes(void) {
    read_case(200);
}

/* A read whose result goes to a slice of the channel's result buffer. */
static void test_a_medium_read_completes(void) {
    read_case(3000);
}

/* A read larger than the kernel's transfer chunk, through libc's I/O buffer. */
static void test_a_large_read_completes(void) {
    read_case(200 * 1024);
}

/* With no read buffer to be had, every large read() goes short (a slice of
 * the result buffer); a short count is not the end of the file, and reading
 * until 0 brings the whole file. */
static void test_a_file_read_without_a_read_buffer_arrives_whole(void) {
    const uint32_t size = 64u * 1024u;
    fsh_reset();
    fill(size);
    fsh_file_set("/data", g_content, size);
    memset(g_got, 0, sizeof(g_got));
    g_fsh_acquire_fail_at_least.size = (int32_t)WASMOS_SYS_FS_IO_MIN;
    g_fsh_acquire_fail_at_least.rc = WASMOS_NOMEM;
    int fd = libc_open("/data", O_RDONLY);
    CHECK(fd > 0, "the open completes");
    ssize_t first = libc_read(fd, g_got, size);
    CHECK(first == (ssize_t)WASMOS_SYS_FS_SLICE_MAX, "a read goes short");
    size_t done = first > 0 ? (size_t)first : 0u;
    for (int i = 0; i < 64 && done < sizeof(g_got); ++i) {
        ssize_t got = libc_read(fd, g_got + done, size);
        if (got <= 0) {
            CHECK(got == 0, "the reads end with the end of the file");
            break;
        }
        done += (size_t)got;
    }
    CHECK(done == size, "reading until 0 brings every byte");
    CHECK(memcmp(g_got, g_content, size) == 0, "the bytes are the file's");
    CHECK(libc_close(fd) == 0, "the close completes");
}

/* Writes inline in the request and from libc's attached I/O buffer land in
 * the file in order. */
static void test_writes_complete(void) {
    fsh_reset();
    fill(150 * 1024);
    int fd = libc_open("/out", O_WRONLY | O_CREAT | O_TRUNC);
    CHECK(fd > 0, "the open completes");
    CHECK(libc_write(fd, g_content, 100) == 100, "a small write completes");
    CHECK(libc_write(fd, g_content + 100, 150 * 1024 - 100) == 150 * 1024 - 100,
          "a large write completes");
    CHECK(libc_close(fd) == 0, "the close completes");
    const fsh_file_t* f = fsh_file("/out");
    CHECK(f && f->size == 150 * 1024, "the file holds every byte");
    CHECK(f && memcmp(f->data, g_content, 150 * 1024) == 0, "in order");
    CHECK(g_fsh_plain_sends == 0, "nothing went to fs-manager's full queue");
    CHECK(g_fsh_yields == 0, "nothing was yielded for");
}

static void test_a_stat_completes(void) {
    fsh_reset();
    fill(1234);
    fsh_file_set("/data", g_content, 1234);
    struct stat st;
    memset(&st, 0, sizeof(st));
    CHECK(libc_stat("/data", &st) == 0, "the stat completes");
    CHECK(st.st_size == 1234, "with the size");
    CHECK((st.st_mode & S_IFMT) == S_IFREG, "and the type");
    CHECK(libc_stat("/missing", &st) == WASMOS_ERR_FS_NOT_FOUND, "a missing file is NOT_FOUND");
    CHECK(g_fsh_plain_sends == 0, "nothing went to fs-manager's full queue");
    CHECK(g_fsh_yields == 0, "nothing was yielded for");
}

/* A listing longer than the caller's buffer holds the whole lines that fit:
 * the chunk whose room takes not even the next line is refused
 * FS_SPAN_TOO_SMALL by the backend (wasmos/fs_listing.h), and that ends the
 * listing, not the call. A buffer that takes no line at all is the refusal. */
static void test_a_listing_longer_than_the_buffer_keeps_what_fits(void) {
    fsh_reset();
    fsh_file_set("alpha", "", 0);
    fsh_file_set("bravo", "", 0);
    fsh_file_set("charlie", "", 0);
    char buf[16];
    memset(buf, 0x55, sizeof(buf));
    ssize_t n = listdir(buf, sizeof(buf));
    CHECK(n == 12, "the listing holds the two whole lines that fit");
    CHECK(n == 12 && memcmp(buf, "alpha\nbravo\n", 13) == 0, "terminated");
    char all[64];
    n = listdir(all, sizeof(all));
    CHECK(n == 20 && strcmp(all, "alpha\nbravo\ncharlie\n") == 0,
          "a buffer that takes every line lists to the end");
    char tiny[4];
    CHECK(listdir(tiny, sizeof(tiny)) == WASMOS_ERR_FS_SPAN_TOO_SMALL,
          "a buffer that takes no line is refused");
    CHECK(g_fsh_plain_sends == 0, "nothing went to fs-manager's full queue");
}

static int run_case(const char* name, void (*fn)(void)) {
    fflush(NULL);
    int pid = fork();
    if (pid == 0) {
        fn();
        printf("  %s: %d checks, %d failures\n", name, g_checks, g_failures);
        fflush(NULL);
        _exit(g_failures ? 1 : 0);
    }
    int status = 0;
    if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0) {
        printf("  [FAIL] %s\n", name);
        return 1;
    }
    return 0;
}

int main(void) {
    int failed = 0;
    printf("test_libc_fs_chan\n");
    failed += run_case("a_small_read_completes", test_a_small_read_completes);
    failed += run_case("a_medium_read_completes", test_a_medium_read_completes);
    failed += run_case("a_large_read_completes", test_a_large_read_completes);
    failed += run_case("a_file_read_without_a_read_buffer_arrives_whole",
                       test_a_file_read_without_a_read_buffer_arrives_whole);
    failed += run_case("writes_complete", test_writes_complete);
    failed += run_case("a_stat_completes", test_a_stat_completes);
    failed += run_case("a_listing_longer_than_the_buffer_keeps_what_fits",
                       test_a_listing_longer_than_the_buffer_keeps_what_fits);
    printf("test_libc_fs_chan: %s\n", failed ? "FAILED" : "ok");
    return failed ? 1 : 0;
}
