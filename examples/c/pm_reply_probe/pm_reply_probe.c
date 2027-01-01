/* pm_reply_probe - the process manager's replies reach a client whose endpoint
 * is full, and one endpoint cannot be owed replies without limit
 * (tests/test_pm_reply.py, docs/architecture/09-process-and-ipc.md,
 * "Reserved Replies").
 *
 * The first steps ask PROC_IPC_STATUS of pid 1, which any process may ask and
 * which the process manager answers at once; the last asks for answers the
 * process manager gives later, through the record that waits for them. Each
 * step prints one "[test] pm reply" line the test reads:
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
 *   deferred    a fourth endpoint, full, asks for a PROC_IPC_SPAWN_PATH of
 *               this probe as a child (answered once the package is read) and
 *               then, full again, for a PROC_IPC_WAIT on that child (answered
 *               once it exits): both replies must arrive behind the 32
 *               messages. Run with the argument "child", the probe sleeps
 *               PROBE_CHILD_MS and exits.
 *
 * Regression: #137 -- the process manager sent each reply once and gave up on
 * IPC_ERR_FULL, so a client whose endpoint was momentarily full (a READDIR's
 * stream frames fill one in a burst) never received its answer and waited
 * forever: a libui window that never opened. */
#include <stdint.h>

#include "stdio.h"
#include "string.h"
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
#define PROBE_ID_SPAWN 0x13B01
#define PROBE_ID_WAIT 0x13B02
#define PROBE_ID_CHILD_STATUS 0x13B03
/* This probe's own path, spawned as the child of the deferred step, and the
 * argument list that makes it one. */
#define PROBE_PATH "/examples/probes/pm_reply_probe.wap"
#define PROBE_CHILD_ARGS "child"
/* How long the child lives: past the spawn reply and the wait request. */
#define PROBE_CHILD_MS 4000
/* Time for the process manager to read the package and spawn the child, so
 * the spawn reply is posted while the endpoint is still full. */
#define PROBE_SPAWN_SETTLE_MS 2500
/* Time for the process manager's next sweep after the child has exited. */
#define PROBE_WAIT_SETTLE_MS 500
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

/* Takes everything queued on `ep` until a PROC_IPC_RESP for `request_id`
 * arrives or the polls are spent. Counts the fill messages taken before it;
 * *answered is 1 once the reply came, with its arg0 in *arg0 and its arg1 in
 * *arg1. */
static void probe_drain_one(int32_t ep, int32_t request_id, int32_t* fills, int32_t* answered,
                            int32_t* arg0, int32_t* arg1) {
    *fills = 0;
    *answered = 0;
    *arg0 = 0;
    *arg1 = 0;
    for (int32_t poll = 0; poll < PROBE_POLLS; ++poll) {
        while (wasmos_ipc_drain(ep) == 1) {
            const int32_t type = wasmos_ipc_last_field(0);
            if (type == PROBE_FILL) {
                (*fills)++;
            } else if (type == PROC_IPC_RESP && wasmos_ipc_last_field(1) == request_id) {
                *answered = 1;
                *arg0 = wasmos_ipc_last_field(2);
                *arg1 = wasmos_ipc_last_field(3);
                return;
            }
        }
        (void)wasmos_sched_sleep_ms(PROBE_POLL_MS);
    }
}

/* Polls PROC_IPC_STATUS of `pid` from `ep` until it reports PROC_STATUS_ZOMBIE
 * or the polls are spent; returns 1 once it has. */
static int32_t probe_await_exit(int32_t proc, int32_t ep, int32_t pid) {
    for (int32_t poll = 0; poll < 4 * PROBE_POLLS; ++poll) {
        int32_t fills = 0;
        int32_t answered = 0;
        int32_t status_pid = 0;
        int32_t status = 0;
        if (wasmos_ipc_send(proc, ep, PROC_IPC_STATUS, PROBE_ID_CHILD_STATUS, pid, 0, 0, 0) != 0) {
            return 0;
        }
        probe_drain_one(ep, PROBE_ID_CHILD_STATUS, &fills, &answered, &status_pid, &status);
        if (answered && status == PROC_STATUS_ZOMBIE) {
            return 1;
        }
        (void)wasmos_sched_sleep_ms(PROBE_POLL_MS);
    }
    return 0;
}

/* The deferred step: a spawn reply and a wait reply, each posted while `ep`
 * is full. `status_ep` asks after the child meanwhile. */
static void probe_deferred(int32_t proc, int32_t ep, int32_t status_ep) {
    static const char path[] = PROBE_PATH;
    static const char args[] = PROBE_CHILD_ARGS;
    const int32_t path_len = (int32_t)sizeof(path) - 1;
    const int32_t args_len = (int32_t)sizeof(args);
    int32_t fills = 0;
    int32_t spawned = 0;
    int32_t pid = 0;
    int32_t flags = 0;
    int32_t waited = 0;
    int32_t wait_pid = 0;
    int32_t exit_status = 0;
    int32_t wait_fills = 0;
    int32_t wait_asked = -1;

    const int32_t bid = wasmos_xfer_buffer_acquire(path_len + 1 + args_len);
    if (bid <= 0 || wasmos_xfer_buffer_write(bid, path, path_len, 0) != 0 ||
        wasmos_xfer_buffer_write(bid, args, args_len, path_len + 1) != 0) {
        printf("[test] pm reply deferred: setup failed\n");
        return;
    }
    (void)probe_fill(ep);
    const int32_t word = (int32_t)(((uint32_t)bid << 12) | ((uint32_t)path_len & 0xFFFu));
    const int32_t spawn_asked =
        wasmos_ipc_send(proc, ep, PROC_IPC_SPAWN_PATH, PROBE_ID_SPAWN, 0, word, args_len, 0);
    (void)wasmos_sched_sleep_ms(PROBE_SPAWN_SETTLE_MS);
    probe_drain_one(ep, PROBE_ID_SPAWN, &fills, &spawned, &pid, &flags);
    (void)wasmos_xfer_buffer_release(bid);

    if (spawned && pid > 0) {
        (void)probe_fill(ep);
        wait_asked = wasmos_ipc_send(proc, ep, PROC_IPC_WAIT, PROBE_ID_WAIT, pid, 0, 0, 0);
        if (wait_asked == 0 && probe_await_exit(proc, status_ep, pid)) {
            (void)wasmos_sched_sleep_ms(PROBE_WAIT_SETTLE_MS);
        }
        probe_drain_one(ep, PROBE_ID_WAIT, &wait_fills, &waited, &wait_pid, &exit_status);
    }
    printf("[test] pm reply deferred: spawn-asked=%d fills=%d spawn=%s wait-asked=%d "
           "fills=%d wait=%s\n",
           (int)spawn_asked,
           (int)fills,
           spawned && pid > 0 ? "yes" : "lost",
           (int)wait_asked,
           (int)wait_fills,
           waited && wait_pid == pid ? "yes" : "lost");
}

int main(int argc, char** argv) {
    if (argc > 1 && strcmp(argv[1], PROBE_CHILD_ARGS) == 0) {
        (void)wasmos_sched_sleep_ms(PROBE_CHILD_MS);
        return 0;
    }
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
    printf(
        "[test] pm reply resend: asked=%d reply=%s\n", (int)resend, replies == 1 ? "yes" : "lost");

    const int32_t deferred = wasmos_ipc_create_endpoint();
    if (deferred < 0) {
        printf("[test] pm reply deferred: setup failed\n");
    } else {
        probe_deferred(proc, deferred, other);
    }
    printf("[test] pm reply done\n");
    return 0;
}
