/* test_libc_stream.c - unit tests for libc's buffered FILE streams
 * (src/libc/src/stream.c), compiled on the host against the real stream.c,
 * stdio.c, scanf.c and string.c.
 *
 * Every POSIX call stream.c makes reaches the FS manager in a guest, one
 * synchronous round trip each, so what these cases pin is both the bytes a
 * caller sees AND how many read/write/lseek calls it took: a seek inside the
 * buffered window, a sequential byte-at-a-time read and a run of small writes
 * must not each cost a round trip. stream.c is compiled on its own with
 * open/close/read/write/lseek renamed to the fakes below (-Dread=fake_read ...),
 * which serve one in-memory file and count calls; the harness keeps the host's
 * write() for its own output. */
#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include "test_shuffle.h"

/* Link-time stand-in for the console_write host call (abi/hostcalls.yaml id
 * 10), which stdio.c's printf family imports. Discards the bytes, reports
 * success; no case writes to the console. */
int32_t wasmos_console_write(int32_t ptr, int32_t len) {
    (void)ptr;
    (void)len;
    return 0;
}

#include "stdio.h"
#include "stdlib.h"
#include "unistd.h"
#include "fcntl.h"
#include "stdio_internal.h"

/* process.c's definition: exit() calls it in a guest; here the case calls it. */
void (*libc_exit_flush_hook)(void) = NULL;

/* ---- the fake FS: one file at descriptor 3 ---- */
#define FAKE_FD 3
#define FAKE_CAP ((size_t)512u * 1024u)

static unsigned char g_file[FAKE_CAP];
static size_t g_file_len;
static size_t g_file_off;
static int g_open;
static int g_reads;
static int g_writes;
static int g_seeks;
/* Largest count one read() answers, to model a backend returning short. */
static size_t g_read_limit;

static void fake_reset(size_t len) {
    for (size_t i = 0; i < len; ++i) {
        g_file[i] = (unsigned char)(i * 7u + (i >> 8));
    }
    g_file_len = len;
    g_file_off = 0;
    g_open = 0;
    g_reads = g_writes = g_seeks = 0;
    g_read_limit = (size_t)-1;
}

int fake_open(const char* path, int flags, ...) {
    (void)path;
    if (g_open) {
        return -1;
    }
    g_open = 1;
    g_file_off = 0;
    if (flags & O_TRUNC) {
        g_file_len = 0;
    }
    if (flags & O_APPEND) {
        g_file_off = g_file_len;
    }
    return FAKE_FD;
}

int fake_close(int fd) {
    if (fd != FAKE_FD || !g_open) {
        return -1;
    }
    g_open = 0;
    return 0;
}

ssize_t fake_read(int fd, void* buf, size_t count) {
    size_t n;
    if (fd != FAKE_FD || !g_open) {
        return -1;
    }
    g_reads++;
    n = g_file_len > g_file_off ? g_file_len - g_file_off : 0;
    if (n > count) {
        n = count;
    }
    if (n > g_read_limit) {
        n = g_read_limit;
    }
    memcpy(buf, g_file + g_file_off, n);
    g_file_off += n;
    return (ssize_t)n;
}

ssize_t fake_write(int fd, const void* buf, size_t count) {
    if (fd != FAKE_FD || !g_open || g_file_off + count > FAKE_CAP) {
        return -1;
    }
    g_writes++;
    memcpy(g_file + g_file_off, buf, count);
    g_file_off += count;
    if (g_file_off > g_file_len) {
        g_file_len = g_file_off;
    }
    return (ssize_t)count;
}

off_t fake_lseek(int fd, off_t offset, int whence) {
    long base;
    if (fd != FAKE_FD || !g_open) {
        return -1;
    }
    g_seeks++;
    base = whence == SEEK_SET ? 0 : whence == SEEK_CUR ? (long)g_file_off : (long)g_file_len;
    if (base + offset < 0) {
        return -1;
    }
    g_file_off = (size_t)(base + offset);
    return (off_t)g_file_off;
}

/* The byte fake_reset put at offset `i`. */
static unsigned char expect_at(size_t i) {
    return (unsigned char)(i * 7u + (i >> 8));
}

/* ---- reading ---- */

/* fgetc over a whole file costs one read per buffer refill, plus the one that
 * finds the end, not one per byte. */
static int test_sequential_fgetc_is_buffered(void) {
    const size_t len = (size_t)100u * 1024u;
    FILE* f;
    fake_reset(len);
    f = fopen("/f", "rb");
    if (!f)
        return __LINE__;
    for (size_t i = 0; i < len; ++i) {
        int ch = fgetc(f);
        if (ch != expect_at(i))
            return __LINE__;
    }
    if (fgetc(f) != EOF || !feof(f))
        return __LINE__;
    if (g_reads > 3 || g_seeks != 0)
        return __LINE__;
    fclose(f);
    return 0;
}

/* Doom's W_Read: fseek(SEEK_SET) then fread, lump after lump. Lumps inside the
 * buffered window cost no call at all, in either direction. */
static int test_seek_inside_window_costs_nothing(void) {
    unsigned char out[512];
    FILE* f;
    int reads;
    fake_reset((size_t)200u * 1024u);
    f = fopen("/f", "rb");
    if (!f)
        return __LINE__;
    if (fseek(f, 1000, SEEK_SET) != 0 || fread(out, 1, 100, f) != 100)
        return __LINE__;
    reads = g_reads;
    if (fseek(f, 30000, SEEK_SET) != 0 || fread(out, 1, sizeof(out), f) != sizeof(out))
        return __LINE__;
    for (size_t i = 0; i < sizeof(out); ++i) {
        if (out[i] != expect_at(30000u + i))
            return __LINE__;
    }
    /* Backwards, still inside the window that starts at 1000. */
    if (fseek(f, 1010, SEEK_SET) != 0 || fread(out, 1, 4, f) != 4 || out[0] != expect_at(1010))
        return __LINE__;
    if (fseek(f, -2, SEEK_CUR) != 0 || fgetc(f) != expect_at(1012))
        return __LINE__;
    if (g_reads != reads)
        return __LINE__;
    /* The first seek, before anything was buffered, was the only lseek. */
    if (g_seeks != 1)
        return __LINE__;
    fclose(f);
    return 0;
}

/* A seek outside the window moves the descriptor once and refills there. */
static int test_seek_outside_window_refills(void) {
    unsigned char out[64];
    FILE* f;
    fake_reset((size_t)400u * 1024u);
    f = fopen("/f", "rb");
    if (!f || fread(out, 1, 16, f) != 16)
        return __LINE__;
    if (fseek(f, 300000, SEEK_SET) != 0 || g_seeks != 1)
        return __LINE__;
    if (fread(out, 1, sizeof(out), f) != sizeof(out))
        return __LINE__;
    for (size_t i = 0; i < sizeof(out); ++i) {
        if (out[i] != expect_at(300000u + i))
            return __LINE__;
    }
    if (ftell(f) != 300000L + (long)sizeof(out) || g_seeks != 1)
        return __LINE__;
    fclose(f);
    return 0;
}

/* A request at least a buffer long goes straight into the caller's memory, and
 * the stream's position stays exact around it. */
static int test_large_fread_bypasses_buffer(void) {
    static unsigned char big[(size_t)150u * 1024u];
    FILE* f;
    fake_reset((size_t)300u * 1024u);
    f = fopen("/f", "rb");
    if (!f || fgetc(f) != expect_at(0))
        return __LINE__;
    if (fread(big, 1, sizeof(big), f) != sizeof(big))
        return __LINE__;
    for (size_t i = 0; i < sizeof(big); ++i) {
        if (big[i] != expect_at(1u + i))
            return __LINE__;
    }
    if (ftell(f) != 1L + (long)sizeof(big))
        return __LINE__;
    if (fgetc(f) != expect_at(1u + sizeof(big)))
        return __LINE__;
    if (g_seeks != 0)
        return __LINE__;
    fclose(f);
    return 0;
}

/* M_FileLength: fseek(SEEK_END) + ftell + fseek(SEEK_SET), then reads from 0. */
static int test_file_length_idiom(void) {
    FILE* f;
    fake_reset(12345u);
    f = fopen("/f", "rb");
    if (!f)
        return __LINE__;
    if (fseek(f, 0, SEEK_END) != 0 || ftell(f) != 12345L)
        return __LINE__;
    if (fseek(f, 0, SEEK_SET) != 0 || fgetc(f) != expect_at(0))
        return __LINE__;
    if (fseek(f, -1, SEEK_END) != 0 || fgetc(f) != expect_at(12344u) || fgetc(f) != EOF)
        return __LINE__;
    if (!feof(f) || fseek(f, 0, SEEK_SET) != 0 || feof(f))
        return __LINE__;
    fclose(f);
    return 0;
}

/* fread past the end returns the whole items it got and raises EOF. */
static int test_short_read_at_end(void) {
    unsigned char out[64];
    FILE* f;
    fake_reset(100u);
    f = fopen("/f", "rb");
    if (!f || fseek(f, 90, SEEK_SET) != 0)
        return __LINE__;
    if (fread(out, 4, 4, f) != 2 || !feof(f) || ferror(f))
        return __LINE__;
    if (out[0] != expect_at(90) || out[7] != expect_at(97))
        return __LINE__;
    fclose(f);
    return 0;
}

/* A backend that answers short is not end of file: fread keeps going. */
static int test_short_backend_reads_continue(void) {
    unsigned char out[3000];
    FILE* f;
    fake_reset(10000u);
    g_read_limit = 700u;
    f = fopen("/f", "rb");
    if (!f || fread(out, 1, sizeof(out), f) != sizeof(out) || feof(f))
        return __LINE__;
    for (size_t i = 0; i < sizeof(out); ++i) {
        if (out[i] != expect_at(i))
            return __LINE__;
    }
    fclose(f);
    return 0;
}

/* fgets and ungetc work out of the buffer. */
static int test_fgets_and_ungetc(void) {
    char line[32];
    FILE* f;
    fake_reset(0);
    memcpy(g_file, "first\nsecond line\nx", 19);
    g_file_len = 19;
    f = fopen("/f", "r");
    if (!f || !fgets(line, sizeof(line), f) || strcmp(line, "first\n") != 0)
        return __LINE__;
    if (fgetc(f) != 's' || ungetc('S', f) != 'S' || fgetc(f) != 'S')
        return __LINE__;
    if (!fgets(line, sizeof(line), f) || strcmp(line, "econd line\n") != 0)
        return __LINE__;
    if (!fgets(line, sizeof(line), f) || strcmp(line, "x") != 0)
        return __LINE__;
    if (fgets(line, sizeof(line), f) != NULL || !feof(f))
        return __LINE__;
    if (g_seeks != 0)
        return __LINE__;
    fclose(f);
    return 0;
}

/* fscanf gives back the byte past each field without a seek. */
static int test_fscanf_needs_no_seek(void) {
    int a = 0, b = 0;
    char word[16];
    FILE* f;
    fake_reset(0);
    memcpy(g_file, "12 34 key\n", 10);
    g_file_len = 10;
    f = fopen("/f", "r");
    if (!f || fscanf(f, "%d %d %15s", &a, &b, word) != 3)
        return __LINE__;
    if (a != 12 || b != 34 || strcmp(word, "key") != 0)
        return __LINE__;
    if (fgetc(f) != '\n' || g_seeks != 0 || g_reads != 1)
        return __LINE__;
    fclose(f);
    return 0;
}

/* ---- writing ---- */

/* Small writes collect in the buffer and leave in one write, at fclose. */
static int test_small_writes_are_batched(void) {
    FILE* f;
    fake_reset(0);
    f = fopen("/f", "w");
    if (!f)
        return __LINE__;
    for (int i = 0; i < 100; ++i) {
        if (fprintf(f, "line %d\n", i) < 0)
            return __LINE__;
    }
    if (fputs("end\n", f) != 0 || fwrite("!", 1, 1, f) != 1)
        return __LINE__;
    if (g_writes != 0)
        return __LINE__;
    if (fclose(f) != 0 || g_writes != 1)
        return __LINE__;
    if (g_file_len < 5 || memcmp(g_file, "line 0\nline 1\n", 14) != 0)
        return __LINE__;
    if (memcmp(g_file + g_file_len - 5, "end\n!", 5) != 0)
        return __LINE__;
    return 0;
}

/* fflush and ftell put pending bytes out first; a large write after pending
 * bytes keeps the order. */
static int test_flush_order_and_large_writes(void) {
    static unsigned char big[(size_t)100u * 1024u];
    FILE* f;
    fake_reset(0);
    for (size_t i = 0; i < sizeof(big); ++i) {
        big[i] = (unsigned char)(i % 251u);
    }
    f = fopen("/f", "wb");
    if (!f || fwrite("abc", 1, 3, f) != 3 || g_writes != 0)
        return __LINE__;
    if (fflush(f) != 0 || g_writes != 1 || g_file_len != 3)
        return __LINE__;
    if (fwrite("de", 1, 2, f) != 2 || ftell(f) != 5L)
        return __LINE__;
    if (fwrite(big, 1, sizeof(big), f) != sizeof(big))
        return __LINE__;
    if (fclose(f) != 0)
        return __LINE__;
    if (g_file_len != 5u + sizeof(big) || memcmp(g_file, "abcde", 5) != 0)
        return __LINE__;
    if (memcmp(g_file + 5, big, sizeof(big)) != 0)
        return __LINE__;
    return 0;
}

/* exit() flushes what is still pending, through the hook the first fopen set. */
static int test_exit_hook_flushes(void) {
    FILE* f;
    fake_reset(0);
    f = fopen("/f", "a");
    if (!f || fputs("pending", f) != 0 || g_writes != 0)
        return __LINE__;
    if (!libc_exit_flush_hook)
        return __LINE__;
    libc_exit_flush_hook();
    if (g_writes != 1 || g_file_len != 7 || memcmp(g_file, "pending", 7) != 0)
        return __LINE__;
    fclose(f);
    return 0;
}

/* A read-only stream refuses writes and the reverse, setting the error flag. */
static int test_mode_is_enforced(void) {
    char c;
    FILE* f;
    fake_reset(10);
    f = fopen("/f", "r");
    if (!f || fwrite("x", 1, 1, f) != 0 || !ferror(f))
        return __LINE__;
    fclose(f);
    f = fopen("/f", "w");
    if (!f || fread(&c, 1, 1, f) != 0 || !ferror(f) || fgetc(f) != EOF)
        return __LINE__;
    fclose(f);
    return 0;
}

int main(void) {
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_sequential_fgetc_is_buffered),
        WASMOS_TEST_CASE(test_seek_inside_window_costs_nothing),
        WASMOS_TEST_CASE(test_seek_outside_window_refills),
        WASMOS_TEST_CASE(test_large_fread_bypasses_buffer),
        WASMOS_TEST_CASE(test_file_length_idiom),
        WASMOS_TEST_CASE(test_short_read_at_end),
        WASMOS_TEST_CASE(test_short_backend_reads_continue),
        WASMOS_TEST_CASE(test_fgets_and_ungetc),
        WASMOS_TEST_CASE(test_fscanf_needs_no_seek),
        WASMOS_TEST_CASE(test_small_writes_are_batched),
        WASMOS_TEST_CASE(test_flush_order_and_large_writes),
        WASMOS_TEST_CASE(test_exit_hook_flushes),
        WASMOS_TEST_CASE(test_mode_is_enforced),
    };
    /* wasmos_test_run_all reports through printf, which is libc's here and
     * goes to the discarding console stub above, so failures are reported
     * through snprintf and the host's write() instead. */
    const int count = (int)(sizeof(cases) / sizeof(cases[0]));
    int order[WASMOS_TEST_MAX_CASES];
    uint64_t seed = wasmos_test_shuffle(order, count);
    for (int i = 0; i < count; ++i) {
        wasmos_test_case_begin(cases[order[i]].name);
        int rc = cases[order[i]].fn();
        wasmos_test_case_end();
        if (rc != 0) {
            char line[160];
            int n = snprintf(line, sizeof(line), "FAIL %s (marker %d)\n", cases[order[i]].name, rc);
            (void)write(1, line, (unsigned long)n);
            wasmos_test_report_seed(seed);
            return 1;
        }
    }
    return 0;
}
