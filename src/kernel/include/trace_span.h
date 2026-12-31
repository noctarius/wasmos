/* trace_span.h - the kernel side of the copy trace (WASMOS_TRACE_MEM): spans a
 * guest opens and closes with the trace_begin / trace_end host calls, timed
 * with timer_now_ns and summed per process, kind (WASMOS_TRACE_KIND_*,
 * abi/constants.yaml) and log2 size bucket. A process's totals are logged when
 * it is reaped. docs/architecture/25-diagnostics-status.md, "Copy Trace".
 *
 * Without WASMOS_TRACE_MEM only the two host-call entry points exist, and both
 * answer WASMOS_UNSUPPORTED. */
#ifndef WASMOS_TRACE_SPAN_H
#define WASMOS_TRACE_SPAN_H

#include <stdint.h>

#include "../../../abi/generated/c/wasmos_constants.h"

#ifndef WASMOS_TRACE_MEM
#define WASMOS_TRACE_MEM 0
#endif

/* Bucket 0 holds spans of 0 bytes; bucket b >= 1 holds [2^(b-1), 2^b), so
 * bucket 32 ends at the largest 32-bit count. */
#define TRACE_SPAN_BUCKETS 33u

/* One bucket's totals. Updated with relaxed atomic adds, since threads of one
 * process close spans on several CPUs at once. */
typedef struct trace_span_bucket {
    uint64_t calls;
    uint64_t bytes;
    uint64_t ns; /* raw span time, host-call overhead included */
} trace_span_bucket_t;

/* A process's totals, embedded in process_t and zeroed with its slot. Kind
 * WASMOS_TRACE_KIND_CALIBRATE has no buckets: its spans set cal_min_ns, the
 * cheapest empty span seen, which the report subtracts from every other span. */
typedef struct trace_span_stats {
    trace_span_bucket_t kinds[WASMOS_TRACE_KIND_COUNT - 1][TRACE_SPAN_BUCKETS];
    uint64_t cal_pairs;
    uint64_t cal_total_ns;
    uint64_t cal_min_ns; /* meaningful once cal_pairs > 0 */
} trace_span_stats_t;

/* The host calls' bodies, for the calling thread and its process. Contracts in
 * abi/hostcalls.yaml (trace_begin, trace_end); without a calling thread both
 * return WASMOS_ERR_KERNEL_NO_CALLER. */
int32_t trace_span_begin(uint32_t kind);
int32_t trace_span_end(uint32_t kind, uint32_t bytes);

/* The bucket a span of `bytes` is summed into. */
uint32_t trace_span_bucket(uint32_t bytes);

/* Add one closed span of `ns` to `stats`. `kind` is below
 * WASMOS_TRACE_KIND_COUNT. */
void trace_span_record(trace_span_stats_t* stats, uint32_t kind, uint32_t bytes, uint64_t ns);

/* Log `stats` as whole "[memtrace]" kernel-log lines, one per kind and bucket
 * that saw a span plus one for the calibration, for process `pid` named
 * `name`; nothing when no span was recorded. Called by the reaper, after every
 * thread of the process is gone. */
void trace_span_report(const trace_span_stats_t* stats, uint32_t pid, const char* name);

#endif
