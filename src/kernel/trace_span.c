/* trace_span.c - the copy trace's kernel side (trace_span.h). The span is
 * timed between the clock read at the end of trace_begin and the one at the
 * start of trace_end, so it holds the guest's work plus the return from one
 * host call and the entry into the next; an empty span (kind CALIBRATE)
 * measures that pair alone, and the report subtracts the cheapest one seen. */
#include "trace_span.h"

#include "../../../abi/generated/c/wasmos_status.h"

#if WASMOS_TRACE_MEM

#include "klog.h"
#include "process.h"
#include "thread.h"
#include "timer.h"

uint32_t trace_span_bucket(uint32_t bytes) {
    return bytes == 0u ? 0u : 32u - (uint32_t)__builtin_clz(bytes);
}

/* Lowers *min to `ns` unless it already holds something no larger. `seen` says
 * whether *min holds a value yet. */
static void store_min(uint64_t* min, uint64_t ns, int seen) {
    uint64_t cur = __atomic_load_n(min, __ATOMIC_RELAXED);
    while (!seen || ns < cur) {
        if (__atomic_compare_exchange_n(min, &cur, ns, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            return;
        }
        seen = 1;
    }
}

void trace_span_record(trace_span_stats_t* stats, uint32_t kind, uint32_t bytes, uint64_t ns) {
    if (kind == WASMOS_TRACE_KIND_CALIBRATE) {
        const uint64_t before = __atomic_fetch_add(&stats->cal_pairs, 1u, __ATOMIC_RELAXED);
        __atomic_fetch_add(&stats->cal_total_ns, ns, __ATOMIC_RELAXED);
        store_min(&stats->cal_min_ns, ns, before != 0u);
        return;
    }
    trace_span_bucket_t* b = &stats->kinds[kind - 1u][trace_span_bucket(bytes)];
    __atomic_fetch_add(&b->calls, 1u, __ATOMIC_RELAXED);
    __atomic_fetch_add(&b->bytes, (uint64_t)bytes, __ATOMIC_RELAXED);
    __atomic_fetch_add(&b->ns, ns, __ATOMIC_RELAXED);
}

int32_t trace_span_begin(uint32_t kind) {
    if (kind >= WASMOS_TRACE_KIND_COUNT) {
        return WASMOS_INVAL;
    }
    thread_t* t = thread_get(thread_current_tid());
    if (!t) {
        return WASMOS_ERR_KERNEL_NO_CALLER;
    }
    t->trace_open_kind = kind + 1u;
    t->trace_open_ns = timer_now_ns();
    return 0;
}

int32_t trace_span_end(uint32_t kind, uint32_t bytes) {
    const uint64_t now = timer_now_ns();
    if (kind >= WASMOS_TRACE_KIND_COUNT) {
        return WASMOS_INVAL;
    }
    thread_t* t = thread_get(thread_current_tid());
    process_t* p = t ? process_get(t->owner_pid) : 0;
    if (!t || !p) {
        return WASMOS_ERR_KERNEL_NO_CALLER;
    }
    if (t->trace_open_kind != kind + 1u) {
        return WASMOS_NOENT;
    }
    t->trace_open_kind = 0;
    trace_span_record(&p->trace_spans, kind, bytes, now - t->trace_open_ns);
    return 0;
}

static const char* const k_kind_names[WASMOS_TRACE_KIND_COUNT] = {
    [WASMOS_TRACE_KIND_CALIBRATE] = "calibrate",
    [WASMOS_TRACE_KIND_MEMCPY] = "memcpy",
    [WASMOS_TRACE_KIND_MEMMOVE] = "memmove",
    [WASMOS_TRACE_KIND_MEMSET] = "memset",
};

/* ns is a bucket's raw time; net_ns subtracts the calibrated pair cost once
 * per call, saturating at 0 (a span cheaper than the cheapest empty one is
 * noise). bucket= is the bucket's lower bound in bytes. */
void trace_span_report(const trace_span_stats_t* stats, uint32_t pid, const char* name) {
    const char* who = name ? name : "?";
    const uint64_t overhead = stats->cal_pairs ? stats->cal_min_ns : 0u;
    int any = stats->cal_pairs != 0u;
    for (uint32_t k = 1; k < WASMOS_TRACE_KIND_COUNT; ++k) {
        for (uint32_t b = 0; b < TRACE_SPAN_BUCKETS; ++b) {
            const trace_span_bucket_t* s = &stats->kinds[k - 1u][b];
            if (s->calls == 0u) {
                continue;
            }
            any = 1;
            const uint64_t cost = s->calls * overhead;
            klog_printf("[memtrace] pid=%u name=%s op=%s bucket=%llu calls=%llu bytes=%llu "
                        "ns=%llu net_ns=%llu\n",
                        (unsigned)pid,
                        who,
                        k_kind_names[k],
                        (unsigned long long)(b == 0u ? 0u : 1ull << (b - 1u)),
                        (unsigned long long)s->calls,
                        (unsigned long long)s->bytes,
                        (unsigned long long)s->ns,
                        (unsigned long long)(s->ns > cost ? s->ns - cost : 0u));
        }
    }
    if (!any) {
        return;
    }
    klog_printf(
        "[memtrace] pid=%u name=%s op=calibrate pairs=%llu min_ns=%llu mean_ns=%llu\n",
        (unsigned)pid,
        who,
        (unsigned long long)stats->cal_pairs,
        (unsigned long long)overhead,
        (unsigned long long)(stats->cal_pairs ? stats->cal_total_ns / stats->cal_pairs : 0u));
}

#else /* !WASMOS_TRACE_MEM */

int32_t trace_span_begin(uint32_t kind) {
    (void)kind;
    return WASMOS_UNSUPPORTED;
}

int32_t trace_span_end(uint32_t kind, uint32_t bytes) {
    (void)kind;
    (void)bytes;
    return WASMOS_UNSUPPORTED;
}

#endif /* WASMOS_TRACE_MEM */
