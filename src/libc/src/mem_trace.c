/* mem_trace.c - the copy trace's guest side (WASMOS_TRACE_MEM, wasm builds
 * only; empty otherwise): memcpy, memmove and memset as a trace span around
 * the untraced functions mem.c then defines. Each call opens a span with the
 * trace_begin host call and closes it with trace_end and its byte count; the
 * kernel times the span and sums it per process, function and log2 size bucket
 * (docs/architecture/25-diagnostics-status.md, "Copy Trace").
 *
 * The first call in a module issues CALIBRATE_PAIRS empty spans first, so the
 * kernel can subtract the cost of the host-call pair itself. A kernel built
 * without the trace answers trace_begin with WASMOS_UNSUPPORTED, and the module
 * then stops tracing. */
#include "string.h"

#if defined(__wasm__) && WASMOS_TRACE_MEM

#include <stdint.h>

#include "wasmos/api.h"
#include "wasmos_driver_abi.h" /* WASMOS_TRACE_KIND_* */

void* wasmos_untraced_memcpy(void* dest, const void* src, size_t count);
void* wasmos_untraced_memmove(void* dest, const void* src, size_t count);
void* wasmos_untraced_memset(void* dest, int value, size_t count);

#define CALIBRATE_PAIRS 64

/* 0 until the first call decides, then 1 while tracing and -1 once the kernel
 * refused. Threads of one module may race on the first call; each then
 * calibrates, which only adds empty spans. */
static int g_trace_state;

static int tracing(void) {
    if (g_trace_state == 0) {
        g_trace_state = -1;
        if (wasmos_trace_begin(WASMOS_TRACE_KIND_CALIBRATE) == 0) {
            wasmos_trace_end(WASMOS_TRACE_KIND_CALIBRATE, 0);
            for (int i = 1; i < CALIBRATE_PAIRS; ++i) {
                wasmos_trace_begin(WASMOS_TRACE_KIND_CALIBRATE);
                wasmos_trace_end(WASMOS_TRACE_KIND_CALIBRATE, 0);
            }
            g_trace_state = 1;
        }
    }
    return g_trace_state > 0;
}

/* trace_end takes the count as a 32-bit word, which a wasm32 size_t is. */
static int32_t span_bytes(size_t count) {
    return (int32_t)(uint32_t)count;
}

void* memcpy(void* dest, const void* src, size_t count) {
    if (!tracing()) {
        return wasmos_untraced_memcpy(dest, src, count);
    }
    wasmos_trace_begin(WASMOS_TRACE_KIND_MEMCPY);
    void* r = wasmos_untraced_memcpy(dest, src, count);
    wasmos_trace_end(WASMOS_TRACE_KIND_MEMCPY, span_bytes(count));
    return r;
}

void* memmove(void* dest, const void* src, size_t count) {
    if (!tracing()) {
        return wasmos_untraced_memmove(dest, src, count);
    }
    wasmos_trace_begin(WASMOS_TRACE_KIND_MEMMOVE);
    void* r = wasmos_untraced_memmove(dest, src, count);
    wasmos_trace_end(WASMOS_TRACE_KIND_MEMMOVE, span_bytes(count));
    return r;
}

void* memset(void* dest, int value, size_t count) {
    if (!tracing()) {
        return wasmos_untraced_memset(dest, value, count);
    }
    wasmos_trace_begin(WASMOS_TRACE_KIND_MEMSET);
    void* r = wasmos_untraced_memset(dest, value, count);
    wasmos_trace_end(WASMOS_TRACE_KIND_MEMSET, span_bytes(count));
    return r;
}

#endif /* __wasm__ && WASMOS_TRACE_MEM */
