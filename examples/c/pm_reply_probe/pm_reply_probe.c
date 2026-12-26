/* pm_reply_probe - the process manager's replies reach a client whose endpoint
 * is full, and one endpoint cannot be owed replies without limit
 * (tests/test_pm_reply.py, docs/architecture/09-process-and-ipc.md,
 * "Reserved Replies").
 *
 * Every request is PROC_IPC_STATUS of pid 1, which any process may ask and
 * which the process manager answers at once. Each step prints one "[test] pm
 * reply" line the test reads:
 *
 *   full-queue  an endpoint fills its own 32 slots, asks, waits, then drains:
 *               the reply must arrive behind the 32 messages.
 *   bound       a second full endpoint keeps asking without draining: the
 *               sends are accepted up to the bound and then refused with
 *               IPC_ERR_FULL, also once the process manager has caught up.
 *   other       a third endpoint asks meanwhile and is answered.
 *   drained     the second endpoint drains: every accepted request was
 *               answered, nothing lost.
 *   resend      once drained, the second endpoint may ask again.
 *
 * Regression: #137 -- the process manager sent each reply once and gave up on
 * IPC_ERR_FULL, so a client whose endpoint was momentarily full (a READDIR's
 * stream frames fill one in a burst) never received its answer and waited
 * forever: a libui window that never opened. */
#include <stdint.h>

#include "stdio.h"
#include "wasmos/api.h"
#include "wasmos/startup.h"
#include "wasmos_driver_abi.h"

/* An opcode no service defines: the messages an endpoint sends itself to fill
 * its own queue. */
#define PROBE_FILL 0x7F37
/* The transport's code for a refused send (abi/errors.yaml, FULL). */
#define PROBE_ERR_FULL (-3)
/* Request ids of each step, so a reply is matched to the step that asked. */
#define PROBE_ID_FULL 0x13701
#define PROBE_ID_BOUND 0x13800
#define PROBE_ID_OTHER 0x13901
#define PROBE_ID_RESEND 0x13A01
/* More sends than any bound may admit: the bound step stops here when nothing
 * refuses it. */
#define PROBE_BOUND_TRIES 200
/* Consecutive refusals, each after a pause in which the process manager drains
 * its own queue, that show a refusal is the bound and not a busy server. */
#define PROBE_BOUND_STABLE 5
#define PROBE_PAUSE_MS 100
/* Polls of an endpoint for an expected reply, PROBE_POLL_MS apart. */
#define PROBE_POLLS 60
#define PROBE_POLL_MS 50

/* Sends `ep` messages to itself until it refuses one; returns how many it
 * holds. */
static int32_t probe_fill(int32_t ep) {
    int32_t n = 0;
    while (n < 64 && wasmos_ipc_send(ep, ep, PROBE_FILL, n, 0, 0, 0, 0) == 0) {
        n++;
    }
    return n;
}

static int32_t probe_ask(int32_t proc, int32_t ep, int32_t request_id) {
    return wasmos_ipc_send(proc, ep, PROC_IPC_STATUS, request_id, 1, 0, 0, 0);
}

/* Takes everything queued on `ep`, polling until `want_replies` replies with
 * request ids in [first_id, first_id + want_replies) have arrived or the polls
 * are spent. Counts the fill messages and the matching replies. */
static void probe_drain(int32_t ep, int32_t first_id, int32_t want_replies, int32_t* fills,
                        int32_t* replies) {
    *fills = 0;
    *replies = 0;
    for (int32_t poll = 0; poll < PROBE_POLLS; ++poll) {
        while (wasmos_ipc_drain(ep) == 1) {
            const int32_t type = wasmos_ipc_last_field(0);
            const int32_t id = wasmos_ipc_last_field(1);
            if (type == PROBE_FILL) {
                (*fills)++;
            } else if (type == PROC_IPC_RESP && id >= first_id && id < first_id + want_replies) {
                (*replies)++;
            }
        }
        if (*replies >= want_replies) {
            return;
        }
        (void)wasmos_sched_sleep_ms(PROBE_POLL_MS);
    }
}

int main(void) {
    const int32_t proc = wasmos_startup_proc_endpoint();
    const int32_t full = wasmos_ipc_create_endpoint();
    const int32_t flood = wasmos_ipc_create_endpoint();
    const int32_t other = wasmos_ipc_create_endpoint();
    int32_t fills = 0;
    int32_t replies = 0;

    if (proc < 0 || full < 0 || flood < 0 || other < 0) {
        printf("[test] pm reply setup failed\n");
        return 1;
    }

    /* The reply is sent while the endpoint is full; draining comes after. */
    const int32_t filled = probe_fill(full);
    const int32_t asked = probe_ask(proc, full, PROBE_ID_FULL);
    (void)wasmos_sched_sleep_ms(500);
    probe_drain(full, PROBE_ID_FULL, 1, &fills, &replies);
    printf("[test] pm reply full-queue: filled=%d asked=%d fills=%d reply=%s\n",
           (int)filled,
           (int)asked,
           (int)fills,
           replies == 1 ? "yes" : "lost");

    /* Asks without ever draining, until the refusals hold. */
    (void)probe_fill(flood);
    int32_t accepted = 0;
    int32_t refused_in_a_row = 0;
    int32_t last_rc = 0;
    for (int32_t tries = 0; tries < PROBE_BOUND_TRIES; ++tries) {
        last_rc = probe_ask(proc, flood, PROBE_ID_BOUND + accepted);
        if (last_rc == 0) {
            accepted++;
            refused_in_a_row = 0;
            continue;
        }
        if (last_rc != PROBE_ERR_FULL) {
            break;
        }
        if (++refused_in_a_row >= PROBE_BOUND_STABLE) {
            break;
        }
        (void)wasmos_sched_sleep_ms(PROBE_PAUSE_MS);
    }
    printf("[test] pm reply bound: accepted=%d refused=%s rc=%d\n",
           (int)accepted,
           refused_in_a_row >= PROBE_BOUND_STABLE ? "held" : "no",
           (int)last_rc);

    /* Another endpoint is served while the flood is refused. */
    const int32_t other_asked = probe_ask(proc, other, PROBE_ID_OTHER);
    probe_drain(other, PROBE_ID_OTHER, 1, &fills, &replies);
    printf("[test] pm reply other: asked=%d reply=%s\n",
           (int)other_asked,
           replies == 1 ? "yes" : "lost");

    /* Every accepted request was answered. */
    probe_drain(flood, PROBE_ID_BOUND, accepted, &fills, &replies);
    printf("[test] pm reply drained: fills=%d replies=%d accepted=%d\n",
           (int)fills,
           (int)replies,
           (int)accepted);

    const int32_t resend = probe_ask(proc, flood, PROBE_ID_RESEND);
    probe_drain(flood, PROBE_ID_RESEND, 1, &fills, &replies);
    printf("[test] pm reply resend: asked=%d reply=%s\n",
           (int)resend,
           replies == 1 ? "yes" : "lost");
    printf("[test] pm reply done\n");
    return 0;
}
