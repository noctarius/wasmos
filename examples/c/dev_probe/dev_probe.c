/* dev_probe - checks the device nodes sysfs serves itself, through /dev.
 *
 * /dev links to /sys/devices/char (docs/architecture/40-sysfs.md, "Layout"),
 * whose null, zero and urandom are STREAMS: no size, no position, every read
 * and write served as it comes. A shell cannot read a bounded amount of an
 * endless stream, so this program does, with plain libc calls:
 *
 *   - stat follows /dev into sysfs and reports a character device of size 0;
 *   - null reads as end of file and takes a write whole;
 *   - zero fills a read with zeros, and a seek on it succeeds;
 *   - zero refuses an open for writing (only null takes writes), and null
 *     opened write-only refuses a read;
 *   - urandom fills two reads with bytes from the hardware entropy provider,
 *     which are neither all zero nor equal.
 *
 * Prints one "dev-probe: <check> ok" line per check, then "dev-probe: ok" and
 * exits 0; the first failing check prints "dev-probe: <check> FAILED" and the
 * program exits 1.
 *
 * Two more modes drive the test owner's echo stream, /sys/test/echo
 * (examples/c/sysfs_probe), whose READ waits until something is written:
 *
 *   dev_probe echo-read     open echo, read once, print "dev-probe: echo-read
 *                           got <bytes>" or "dev-probe: echo-read failed"
 *   dev_probe echo-write T  stat echo (a character device, writable), open it
 *                           write-only, write T, print "dev-probe: echo-write
 *                           ok"
 *
 * And two drive /dev/tty, which vt serves (40-sysfs.md, "`tty`"): it reaches
 * the terminal of the process that opens it.
 *
 *   dev_probe tty-read      open /dev/tty, print "dev-probe: tty-read
 *                           waiting", read one line, print "dev-probe:
 *                           tty-read got <line>" without its newline, or
 *                           "dev-probe: tty-read failed". A READ returns the
 *                           bytes typed so far, which on a terminal the shell
 *                           keeps raw can be part of a line, so it reads until
 *                           the newline.
 *   dev_probe tty-write T   open /dev/tty write-only, write "tty-out:T\n",
 *                           print "dev-probe: tty-write ok"
 *
 * echo-read prints its "waiting" line too. An open that fails prints
 * "dev-probe: <mode> open FAILED".
 *
 * Both read modes announce READY once the stream is open, before they print
 * "waiting" and block in the read: a reader started as a supervised unit is
 * killed when it has not announced READY within the supervisor's
 * ready_timeout_ms (docs/architecture/15-drivers-and-services.md,
 * "Lifecycle"), and its read waits for as long as nothing is written. The
 * announcement is the proc_notify_ready host call, which latches READY
 * without an IPC exchange (docs/architecture/09-process-and-ipc.md); a shell
 * running the probe in the foreground waits for its exit and ignores it. */
#include "fcntl.h"
#include "stdio.h"
#include "string.h"
#include "sys/stat.h"
#include "unistd.h"
#include "wasmos/api.h"

#define ENTROPY_BYTES 32

static int failed(const char* check) {
    printf("dev-probe: %s FAILED\n", check);
    return 1;
}

static void passed(const char* check) {
    printf("dev-probe: %s ok\n", check);
}

/* Reads exactly `n` bytes of a stream: a stream may answer a read short (the
 * entropy provider returns what it has), and only an error or end of file ends
 * it early. Returns 1 when all `n` bytes arrived. */
static int read_full(int fd, unsigned char* p, size_t n) {
    size_t got = 0;
    while (got < n) {
        ssize_t rc = read(fd, p + got, n - got);
        if (rc <= 0) {
            return 0;
        }
        got += (size_t)rc;
    }
    return 1;
}

static int all_zero(const unsigned char* p, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        if (p[i] != 0) {
            return 0;
        }
    }
    return 1;
}

#define ECHO_PATH "/sys/test/echo"

#define TTY_PATH "/dev/tty"

/* Open `path`, read once -- or, with `line` set, until a newline -- and print
 * what came, as mode `mode`. */
static int stream_read(const char* path, const char* mode, int line) {
    static char got[64];
    char check[32];
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        snprintf(check, sizeof(check), "%s open", mode);
        return failed(check);
    }
    /* The stream is open: the reader is up, whatever its read waits for. */
    (void)wasmos_proc_notify_ready();
    /* Only input typed after the open reaches a /dev/tty reader. */
    printf("dev-probe: %s waiting\n", mode);
    ssize_t n = 0;
    for (;;) {
        ssize_t r = read(fd, got + n, sizeof(got) - 1u - (size_t)n);
        if (r <= 0) {
            break;
        }
        n += r;
        if (!line || got[n - 1] == '\n' || (size_t)n == sizeof(got) - 1u) {
            break;
        }
    }
    close(fd);
    if (n <= 0) {
        printf("dev-probe: %s failed\n", mode);
        return 1;
    }
    if (got[n - 1] == '\n') {
        n--;
    }
    got[n] = '\0';
    printf("dev-probe: %s got %s\n", mode, got);
    return 0;
}

static int tty_write(const char* text) {
    static char line[96];
    int len = snprintf(line, sizeof(line), "tty-out:%s\n", text);
    if (len <= 0 || (size_t)len >= sizeof(line)) {
        return failed("tty-write text");
    }
    int fd = open(TTY_PATH, O_WRONLY);
    if (fd < 0) {
        return failed("tty-write open");
    }
    ssize_t n = write(fd, line, (size_t)len);
    close(fd);
    if (n != (ssize_t)len) {
        return failed("tty-write write");
    }
    passed("tty-write");
    return 0;
}

static int echo_write(const char* text) {
    struct stat st;
    size_t len = strlen(text);
    if (stat(ECHO_PATH, &st) != 0 || (st.st_mode & S_IFMT) != S_IFCHR || (st.st_mode & 0222) == 0) {
        return failed("echo-write stat");
    }
    int fd = open(ECHO_PATH, O_WRONLY);
    if (fd < 0) {
        return failed("echo-write open");
    }
    ssize_t n = write(fd, text, len);
    close(fd);
    if (n != (ssize_t)len) {
        return failed("echo-write write");
    }
    passed("echo-write");
    return 0;
}

int main(int argc, char** argv) {
    static unsigned char buf[64];
    static unsigned char first[ENTROPY_BYTES];
    static unsigned char second[ENTROPY_BYTES];
    struct stat st;
    int fd;

    if (argc >= 2 && strcmp(argv[1], "echo-read") == 0) {
        return stream_read(ECHO_PATH, "echo-read", 0);
    }
    if (argc >= 2 && strcmp(argv[1], "tty-read") == 0) {
        return stream_read(TTY_PATH, "tty-read", 1);
    }
    if (argc >= 3 && strcmp(argv[1], "tty-write") == 0) {
        return tty_write(argv[2]);
    }
    if (argc >= 3 && strcmp(argv[1], "echo-write") == 0) {
        return echo_write(argv[2]);
    }

    if (stat("/dev/null", &st) != 0 || (st.st_mode & S_IFMT) != S_IFCHR || st.st_size != 0) {
        return failed("null stat");
    }
    passed("null stat");

    fd = open("/dev/null", O_RDONLY);
    if (fd < 0 || read(fd, buf, sizeof(buf)) != 0) {
        return failed("null read");
    }
    close(fd);
    passed("null read");

    memset(buf, 'x', sizeof(buf));
    fd = open("/dev/null", O_WRONLY);
    if (fd < 0 || write(fd, buf, sizeof(buf)) != (ssize_t)sizeof(buf)) {
        return failed("null write");
    }
    if (read(fd, buf, sizeof(buf)) >= 0) {
        return failed("null write-only read refused");
    }
    close(fd);
    passed("null write");

    memset(buf, 0xAA, sizeof(buf));
    fd = open("/dev/zero", O_RDONLY);
    if (fd < 0 || read(fd, buf, sizeof(buf)) != (ssize_t)sizeof(buf) ||
        !all_zero(buf, sizeof(buf))) {
        return failed("zero read");
    }
    if (lseek(fd, 10, SEEK_SET) < 0) {
        return failed("zero seek");
    }
    close(fd);
    passed("zero read");

    fd = open("/dev/zero", O_WRONLY);
    if (fd >= 0) {
        close(fd);
        return failed("zero write refused");
    }
    passed("zero write refused");

    fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0 || !read_full(fd, first, sizeof(first)) || !read_full(fd, second, sizeof(second))) {
        return failed("urandom read");
    }
    close(fd);
    if (all_zero(first, sizeof(first)) || memcmp(first, second, sizeof(first)) == 0) {
        return failed("urandom read");
    }
    passed("urandom read");

    puts("dev-probe: ok");
    return 0;
}
