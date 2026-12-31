/* Host unit test for the copy trace's kernel side (src/kernel/trace_span.c,
 * built with WASMOS_TRACE_MEM=1): the trace_begin / trace_end bodies, the
 * per-process totals they keep, and the "[memtrace]" report.
 *
 * Two threads of one process and a stand-in clock are the fixture. Checked: a
 * span is timed from the clock read in begin to the one in end; spans land in
 * the right log2 bucket per kind with their calls and bytes; an end without a
 * matching open span records nothing and answers WASMOS_NOENT; an unknown kind
 * answers WASMOS_INVAL; a begin while a span is open replaces it; each thread
 * keeps its own open span; CALIBRATE spans set the minimum the report
 * subtracts; and the report prints one whole line per bucket plus the
 * calibration, nothing for a process that traced nothing. */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "process.h"
#include "thread.h"
#include "trace_span.h"
#include "wasmos_status.h"

static process_t g_proc;
static thread_t g_threads[2];
static uint32_t g_current_tid;
static uint64_t g_now;
static char g_log[8192];
static size_t g_log_len;

thread_t* thread_get(uint32_t tid) {
    return (tid == 1u || tid == 2u) ? &g_threads[tid - 1u] : 0;
}
uint32_t thread_current_tid(void) {
    return g_current_tid;
}
process_t* process_get(uint32_t pid) {
    return pid == g_proc.pid ? &g_proc : 0;
}
uint64_t timer_now_ns(void) {
    return g_now;
}
void klog_printf(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(g_log + g_log_len, sizeof(g_log) - g_log_len, fmt, ap);
    va_end(ap);
    if (n > 0) {
        g_log_len += (size_t)n;
    }
}

static int g_failures;
#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            g_failures++;                                                                          \
            printf("  [FAIL] %s (%s:%d)\n", (msg), __FILE__, __LINE__);                            \
        }                                                                                          \
    } while (0)

static void fixture(void) {
    memset(&g_proc, 0, sizeof(g_proc));
    memset(g_threads, 0, sizeof(g_threads));
    g_proc.pid = 7;
    g_threads[0].owner_pid = 7;
    g_threads[1].owner_pid = 7;
    g_current_tid = 1;
    g_now = 1000;
    g_log_len = 0;
    g_log[0] = '\0';
}

/* A span of `ns` nanoseconds over `bytes` on the current thread. */
static int32_t span(uint32_t kind, uint32_t bytes, uint64_t ns) {
    int32_t rc = trace_span_begin(kind);
    if (rc != 0) {
        return rc;
    }
    g_now += ns;
    return trace_span_end(kind, bytes);
}

static void test_buckets(void) {
    CHECK(trace_span_bucket(0) == 0, "0 bytes: bucket 0");
    CHECK(trace_span_bucket(1) == 1, "1 byte: bucket 1 [1,2)");
    CHECK(trace_span_bucket(4095) == 12 && trace_span_bucket(4096) == 13, "4096 starts bucket 13");
    CHECK(trace_span_bucket(0xFFFFFFFFu) == 32, "the largest count: bucket 32");
}

static void test_spans_are_timed_and_summed(void) {
    fixture();
    CHECK(span(WASMOS_TRACE_KIND_MEMCPY, 4096, 300) == 0, "memcpy span");
    CHECK(span(WASMOS_TRACE_KIND_MEMCPY, 5000, 500) == 0, "memcpy span, same bucket");
    CHECK(span(WASMOS_TRACE_KIND_MEMSET, 4096, 70) == 0, "memset span");
    const trace_span_bucket_t* b = &g_proc.trace_spans.kinds[WASMOS_TRACE_KIND_MEMCPY - 1][13];
    CHECK(b->calls == 2 && b->bytes == 9096 && b->ns == 800, "memcpy bucket 13 totals");
    b = &g_proc.trace_spans.kinds[WASMOS_TRACE_KIND_MEMSET - 1][13];
    CHECK(b->calls == 1 && b->bytes == 4096 && b->ns == 70, "memset kept apart");
    CHECK(g_proc.trace_spans.kinds[WASMOS_TRACE_KIND_MEMMOVE - 1][13].calls == 0,
          "memmove untouched");
}

static void test_refusals_record_nothing(void) {
    fixture();
    CHECK(trace_span_end(WASMOS_TRACE_KIND_MEMCPY, 8) == WASMOS_NOENT, "end without begin");
    CHECK(trace_span_begin(WASMOS_TRACE_KIND_COUNT) == WASMOS_INVAL, "unknown kind, begin");
    CHECK(trace_span_end(WASMOS_TRACE_KIND_COUNT, 8) == WASMOS_INVAL, "unknown kind, end");
    CHECK(trace_span_begin(WASMOS_TRACE_KIND_MEMCPY) == 0, "begin memcpy");
    CHECK(trace_span_end(WASMOS_TRACE_KIND_MEMSET, 8) == WASMOS_NOENT, "end of another kind");
    CHECK(trace_span_end(WASMOS_TRACE_KIND_MEMCPY, 8) == 0, "the open span still closes");
    CHECK(trace_span_end(WASMOS_TRACE_KIND_MEMCPY, 8) == WASMOS_NOENT, "and only once");
    g_current_tid = 0;
    CHECK(trace_span_begin(WASMOS_TRACE_KIND_MEMCPY) == WASMOS_ERR_KERNEL_NO_CALLER, "no thread");
    uint64_t calls = 0;
    for (uint32_t k = 0; k < WASMOS_TRACE_KIND_COUNT - 1; ++k)
        for (uint32_t i = 0; i < TRACE_SPAN_BUCKETS; ++i)
            calls += g_proc.trace_spans.kinds[k][i].calls;
    CHECK(calls == 1, "only the matched span counted");
}

static void test_begin_replaces_and_threads_are_separate(void) {
    fixture();
    CHECK(trace_span_begin(WASMOS_TRACE_KIND_MEMCPY) == 0, "begin, thread 1");
    g_now += 1000;
    g_current_tid = 2;
    CHECK(trace_span_begin(WASMOS_TRACE_KIND_MEMCPY) == 0, "begin, thread 2");
    g_now += 10;
    CHECK(trace_span_end(WASMOS_TRACE_KIND_MEMCPY, 16) == 0, "thread 2 closes its own");
    g_current_tid = 1;
    CHECK(trace_span_begin(WASMOS_TRACE_KIND_MEMCPY) == 0, "begin again, thread 1");
    g_now += 20;
    CHECK(trace_span_end(WASMOS_TRACE_KIND_MEMCPY, 16) == 0, "thread 1 closes the newer span");
    const trace_span_bucket_t* b = &g_proc.trace_spans.kinds[WASMOS_TRACE_KIND_MEMCPY - 1][5];
    CHECK(b->calls == 2 && b->ns == 30, "10 ns + 20 ns, the replaced span dropped");
}

static void test_report(void) {
    fixture();
    trace_span_report(&g_proc.trace_spans, 7, "quiet");
    CHECK(g_log_len == 0, "a process that traced nothing reports nothing");
    CHECK(span(WASMOS_TRACE_KIND_CALIBRATE, 0, 120) == 0, "calibrate");
    CHECK(span(WASMOS_TRACE_KIND_CALIBRATE, 0, 100) == 0, "calibrate, cheaper");
    CHECK(span(WASMOS_TRACE_KIND_CALIBRATE, 0, 140) == 0, "calibrate, dearer");
    CHECK(span(WASMOS_TRACE_KIND_MEMMOVE, 1048576, 150000) == 0, "1 MiB memmove");
    CHECK(span(WASMOS_TRACE_KIND_MEMMOVE, 1048576, 150000) == 0, "and another");
    CHECK(span(WASMOS_TRACE_KIND_MEMSET, 3, 90) == 0, "a memset cheaper than the pair");
    trace_span_report(&g_proc.trace_spans, 7, "probe");
    CHECK(strstr(g_log,
                 "[memtrace] pid=7 name=probe op=memmove bucket=1048576 calls=2 bytes=2097152 "
                 "ns=300000 net_ns=299800\n") != 0,
          "memmove line, net of two pair costs");
    CHECK(strstr(g_log,
                 "[memtrace] pid=7 name=probe op=memset bucket=2 calls=1 bytes=3 ns=90 "
                 "net_ns=0\n") != 0,
          "net time saturates at 0");
    CHECK(strstr(g_log,
                 "[memtrace] pid=7 name=probe op=calibrate pairs=3 min_ns=100 mean_ns=120\n") != 0,
          "calibration line");
    int lines = 0;
    for (size_t i = 0; i < g_log_len; ++i)
        lines += g_log[i] == '\n';
    CHECK(lines == 3, "one line per bucket plus the calibration");
}

int main(void) {
    test_buckets();
    test_spans_are_timed_and_summed();
    test_refusals_record_nothing();
    test_begin_replaces_and_threads_are_separate();
    test_report();
    if (g_failures) {
        printf("test_trace_span: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_trace_span: ok\n");
    return 0;
}
