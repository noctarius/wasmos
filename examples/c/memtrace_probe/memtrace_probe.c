/* memtrace_probe - the copy trace (WASMOS_TRACE_MEM) observed by a guest.
 *
 * First the trace host calls' answers, printed as one line:
 *
 *   "memtrace_probe: unopened=<rc> invalid=<rc> pair=<rc>/<rc>"
 *
 * trace_end of a span that is not open, trace_begin of a kind past
 * WASMOS_TRACE_KIND_COUNT, and an empty CALIBRATE span. A kernel with the
 * trace answers WASMOS_NOENT, WASMOS_INVAL and 0/0; one without it
 * WASMOS_UNSUPPORTED to all four.
 *
 * Then a workload whose calls land in buckets nothing else in the probe
 * reaches, so the kernel's "[memtrace]" summary for this process states
 * exactly these counts (tests/test_mem_trace.py): memcpy 37 x 65536 bytes
 * (bucket 65536), memmove 11 x 200000 bytes, overlapping (bucket 131072),
 * memset 5 x 3000000 bytes (bucket 2097152). Ends with
 * "memtrace_probe: done".
 *
 * Built twice: memtrace_probe takes libc (and its traced memory functions)
 * from libc.a, memtrace_probe_pie from libc.wlp. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wasmos/api.h"
#include "wasmos_driver_abi.h" /* WASMOS_TRACE_KIND_* */

#define COPY_SIZE 65536u
#define COPY_CALLS 37u
#define MOVE_SIZE 200000u
#define MOVE_CALLS 11u
#define FILL_SIZE 3000000u
#define FILL_CALLS 5u

/* Sizes read at run time, so the compiler cannot expand a call inline. */
static volatile size_t g_copy_size = COPY_SIZE;
static volatile size_t g_move_size = MOVE_SIZE;
static volatile size_t g_fill_size = FILL_SIZE;

int main(void) {
    const int32_t unopened = wasmos_trace_end(WASMOS_TRACE_KIND_MEMCPY, 0);
    const int32_t invalid = wasmos_trace_begin(WASMOS_TRACE_KIND_COUNT);
    const int32_t begin = wasmos_trace_begin(WASMOS_TRACE_KIND_CALIBRATE);
    const int32_t end = wasmos_trace_end(WASMOS_TRACE_KIND_CALIBRATE, 0);
    printf("memtrace_probe: unopened=%d invalid=%d pair=%d/%d\n",
           (int)unopened,
           (int)invalid,
           (int)begin,
           (int)end);

    uint8_t* fill = malloc(FILL_SIZE);
    uint8_t* src = malloc(COPY_SIZE);
    if (!fill || !src) {
        printf("memtrace_probe: FAIL buffers\n");
        free(src);
        free(fill);
        return 1;
    }
    for (unsigned i = 0; i < FILL_CALLS; ++i)
        memset(fill, (int)i, g_fill_size);
    for (unsigned i = 0; i < COPY_CALLS; ++i)
        memcpy(fill, src, g_copy_size);
    for (unsigned i = 0; i < MOVE_CALLS; ++i)
        memmove(fill + 1, fill, g_move_size);
    free(src);
    free(fill);
    printf("memtrace_probe: done\n");
    return 0;
}
