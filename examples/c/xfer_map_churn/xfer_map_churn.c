/* xfer_map_churn - mapping and unmapping transfer buffers reuses linear memory.
 *
 * A libui window resizes by mapping its new surface and only then unmapping
 * the old one, so two surfaces are mapped at once and each new one is placed
 * while the previous is still live. This replays that pattern: ROUNDS times,
 * map a fresh WINDOW_BYTES buffer, then unmap and release the one before it.
 * It prints the lowest offset and the highest window end it saw:
 *
 *     [test] xfer map churn span <lowest> <highest end> rounds <n>
 *
 * With freed windows reused, the span stays within a few windows whatever
 * ROUNDS is. Without reuse every window lands above all earlier ones and the
 * span grows by a window per round until a map fails, which ends the run
 * early ("rounds" below ROUNDS).
 *
 * `xfer_map_churn release` releases each previous buffer without unmapping
 * it, as an owner done with a buffer may: the release revokes the owner's
 * window, and being the owner's own act it frees the window's range too
 * (docs/architecture/12-dma-transfers.md, "CPU windows"), so the span stays
 * within a few windows as well.
 *
 * Regression: #418 -- placement never reused an unmapped window's range, so a
 * resizing libui window climbed its linear memory until mapping failed (and,
 * before #417, panicked the kernel).
 * Regression: #1084 -- with revoked windows kept reserved, an owner's release
 * that did not also free its own window would leave every released buffer's
 * range reserved, and the `release` run would climb the same way. */
#include <stdint.h>

#include "stdio.h"
#include "string.h"
#include "wasmos/api.h"

#define ROUNDS 64
#define WINDOW_BYTES (1024 * 1024)

int main(int argc, char** argv) {
    const int unmap = !(argc >= 2 && strcmp(argv[1], "release") == 0);
    int32_t prev_bid = -1;
    uint32_t lowest = 0xFFFFFFFFu;
    uint32_t highest_end = 0;
    int rounds = 0;
    for (; rounds < ROUNDS; ++rounds) {
        const int32_t bid = wasmos_xfer_buffer_acquire(WINDOW_BYTES);
        if (bid <= 0) {
            printf("[test] xfer map churn acquire failed: %d\n", (int)bid);
            break;
        }
        const int32_t off = wasmos_xfer_buffer_map(bid);
        if (off < 0) {
            printf("[test] xfer map churn map failed: %d\n", (int)off);
            (void)wasmos_xfer_buffer_release(bid);
            break;
        }
        if ((uint32_t)off < lowest) {
            lowest = (uint32_t)off;
        }
        if ((uint32_t)off + WINDOW_BYTES > highest_end) {
            highest_end = (uint32_t)off + WINDOW_BYTES;
        }
        if (prev_bid > 0) {
            if (unmap) {
                (void)wasmos_xfer_buffer_unmap(prev_bid);
            }
            (void)wasmos_xfer_buffer_release(prev_bid);
        }
        prev_bid = bid;
    }
    if (prev_bid > 0) {
        (void)wasmos_xfer_buffer_unmap(prev_bid);
        (void)wasmos_xfer_buffer_release(prev_bid);
    }
    printf("[test] xfer map churn span %u %u rounds %d\n",
           (unsigned)lowest,
           (unsigned)highest_end,
           rounds);
    return 0;
}
