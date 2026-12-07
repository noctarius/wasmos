/* klog_backlog.c - see klog_backlog.h. */

#include "klog_backlog.h"

void klog_backlog_start(klog_backlog_t* b, const kmsg_t* k) {
    b->seq = k->next;
}

/* The line that stands in for kernel log the kmsg ring overwrote before it
 * could be published: "[kernel log: <lost> bytes not shown]\n". Returns its
 * length; `cap` holds it for any 64-bit count. */
static uint32_t klog_backlog_lost_line(char* out, uint32_t cap, uint64_t lost) {
    static const char head[] = "[kernel log: ";
    static const char tail[] = " bytes not shown]\n";
    char digits[20];
    uint32_t nd = 0;
    uint32_t n = 0;
    do {
        digits[nd++] = (char)('0' + (lost % 10u));
        lost /= 10u;
    } while (lost != 0u && nd < sizeof(digits));
    if (sizeof(head) - 1u + nd + sizeof(tail) - 1u > cap) {
        return 0;
    }
    for (uint32_t i = 0; i < sizeof(head) - 1u; ++i) {
        out[n++] = head[i];
    }
    while (nd > 0u) {
        out[n++] = digits[--nd];
    }
    for (uint32_t i = 0; i < sizeof(tail) - 1u; ++i) {
        out[n++] = tail[i];
    }
    return n;
}

int klog_backlog_drain(klog_backlog_t* b, const kmsg_t* k, uint32_t record_max,
                       klog_backlog_publish_fn publish, void* user) {
    char text[256];

    if (record_max == 0u) {
        return 0;
    }
    if (record_max > sizeof(text)) {
        record_max = (uint32_t)sizeof(text);
    }
    for (;;) {
        const uint64_t first = kmsg_first(k);
        if (b->seq < first) {
            uint32_t n = klog_backlog_lost_line(text, (uint32_t)sizeof(text), first - b->seq);
            if (n > record_max) {
                n = record_max;
            }
            if (n > 0u && publish(user, text, n) != 0) {
                return 0;
            }
            b->seq = first;
        }
        if (b->seq >= k->next) {
            return 1;
        }
        uint64_t at = b->seq;
        int32_t got = kmsg_read(k, &at, (uint8_t*)text, record_max);
        if (got <= 0 || at != b->seq) {
            /* Overwritten between the two reads: report it on the next turn. */
            continue;
        }
        uint32_t n = (uint32_t)got;
        /* A record that does not reach the end of the log ends at its last
         * line end, so the line after it starts a record of its own. */
        if (b->seq + n < k->next) {
            for (uint32_t i = n; i > 0u; --i) {
                if (text[i - 1u] == '\n') {
                    n = i;
                    break;
                }
            }
        }
        if (publish(user, text, n) != 0) {
            return 0;
        }
        b->seq += n;
    }
}
