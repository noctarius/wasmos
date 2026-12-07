#ifndef WASMOS_KERNEL_KLOG_BACKLOG_H
#define WASMOS_KERNEL_KLOG_BACKLOG_H

/* klog_backlog - kernel log on its way into the vt's console ring.
 *
 * Once the vt registers its console ring it is the only writer of COM1:
 * kernel log reaches the serial line as records in that ring, which the vt
 * writes out between whole records of every other slot. Kernel log is written
 * from contexts that may not wait for the vt -- interrupt handlers, the
 * scheduler, the logging path under its spinlock -- so when the ring is full it
 * is not transmitted around the vt but queued. The queue is the kmsg ring
 * (kmsg.h), which holds every kernel-log byte anyway: the backlog is one
 * cursor into it, the sequence number of the first byte not yet published.
 *
 * klog_backlog_drain publishes from the cursor as far as the console ring takes
 * records, in order, and is called after every kernel-log append and whenever
 * the vt has drained the ring. A record holds at most `record_max` bytes and
 * ends at the last line end it holds when there is one, so a line of up to a
 * record's length is never split. Kernel log the kmsg ring overwrote before
 * it could be published is replaced by one line saying how much is missing;
 * the kernel-log port and dmesg read the ring independently.
 *
 * Callers serialize every call (the serial lock); nothing here blocks. */

#include <stdint.h>

#include "kmsg.h"

/* Publish `len` bytes of text as one record. Returns 0 when the console ring
 * took it, non-zero when it is full (nothing was published). */
typedef int (*klog_backlog_publish_fn)(void* user, const char* text, uint32_t len);

typedef struct {
    uint64_t seq; /* sequence number of the first byte not yet published */
} klog_backlog_t;

/* Start publishing at the kmsg ring's next byte: what came before was already
 * transmitted by the kernel itself, while no console ring was registered. */
void klog_backlog_start(klog_backlog_t* b, const kmsg_t* k);

/* Publish the backlog as far as `publish` takes records of at most
 * `record_max` bytes (> 0). Returns 1 when nothing is left, 0 when the console
 * ring is full and the rest waits for the next drain. */
int klog_backlog_drain(klog_backlog_t* b, const kmsg_t* k, uint32_t record_max,
                       klog_backlog_publish_fn publish, void* user);

#endif
