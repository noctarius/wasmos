/* xfer_borrow - a borrower's CPU window over another process's transfer buffer
 * (xfer_buffer_map_borrow, docs/architecture/12 "CPU windows").
 *
 * Two instances of this app play the two sides; the test harness starts both
 * from the shell:
 *
 *   xfer_borrow peer             the BORROWER: prints its endpoint, then maps
 *                                every borrow the owner sends it and reports
 *                                what its window shows after each step
 *   xfer_borrow owner <ep>       the OWNER of the main scenarios, which ends by
 *                                exiting with the last borrow still granted
 *   xfer_borrow owner <ep> trap  the OWNER of the read-only store scenario, in
 *                                which the peer stores into a read-only window
 *                                and must die without taking the kernel along
 *
 * The two sides drive each other with one-way messages: every message names a
 * scenario and a step, and each side answers by sending the next one. Neither
 * side sends and then waits for an answer to that send.
 *
 * Scenarios (owner -> peer MAP; peer -> owner MAPPED; owner acts; owner -> peer
 * CHECK; peer -> owner DONE):
 *   1 read/write borrow: the window shows the owner's bytes, a store through it
 *     reaches the owner, and an unborrow detaches it.
 *   2 read-only borrow: asking for a writable window is refused, the window
 *     shows the owner's bytes, a host call that would write into it is refused,
 *     and the owner's release detaches it.
 *   3 read-only borrow, then the owner exits: the window detaches once the
 *     owner is gone.
 *   4 (trap) read-only borrow, then the peer stores into it: the peer traps. */
#include <stdint.h>

#include "stdio.h"
#include "stdlib.h"
#include "string.h"
#include "wasmos/api.h"
#include "wasmos_driver_abi.h"

/* This test's private message types, between two instances of this app. */
#define XB_MSG_MAP 0x7F00     /* owner -> peer: arg0 scenario, arg1 borrow, arg2 flags */
#define XB_MSG_MAPPED 0x7F01  /* peer -> owner: arg0 scenario */
#define XB_MSG_CHECK 0x7F02   /* owner -> peer: arg0 scenario */
#define XB_MSG_DONE 0x7F03    /* peer -> owner: arg0 scenario */
#define XB_MSG_EXITING 0x7F04 /* owner -> peer: the owner returns right after */

#define XB_BYTES 4096

/* One distinct byte per scenario, never 0 (a fresh page) or another's. */
#define XB_FILL_RW 0xA1
#define XB_FILL_RW_PEER 0xB2
#define XB_FILL_RELEASE 0xC3
#define XB_FILL_EXIT 0xD4
#define XB_FILL_TRAP 0xE5

/* How long the peer waits for an exited owner's revoke to reach its window:
 * the owner's EXITING message arrives before the owner is reaped, and its
 * borrows are revoked by the reap. Generous, because an emulated CPU reaps
 * slowly; a detach that never comes still fails. */
#define XB_EXIT_WAIT_MS 10000
#define XB_EXIT_POLL_MS 20

static int all_equal(const uint8_t* p, uint8_t byte, int32_t len) {
    for (int32_t i = 0; i < len; ++i) {
        if (p[i] != byte) {
            return 0;
        }
    }
    return 1;
}

static void say(const char* line) {
    putsn(line, (int32_t)strlen(line));
}

static int32_t field(int32_t f) {
    return wasmos_ipc_last_field(f);
}

/* ---------------------------------------------------------------- peer */

static uint8_t* g_window[5];
/* A select set over the peer's own endpoint, used as a timed wait: nothing
 * else is sent to the peer once its owner has exited. */
static int32_t g_wait_set = -1;

static void sleep_ms(int32_t ms) {
    (void)wasmos_ipc_select_wait_timeout(g_wait_set, ms);
}

static void peer_map(int32_t ep, int32_t owner_ep, int32_t scenario, int32_t borrow,
                     int32_t flags) {
    if (scenario == 2) {
        int32_t rc = wasmos_xfer_buffer_map_borrow(
            borrow, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE);
        if (rc == WASMOS_ERR_XFER_BUFFER_INSUFFICIENT_RIGHTS) {
            say("[xfer-borrow] writable window on a read-only borrow refused ok\n");
        } else {
            printf("[xfer-borrow] writable window on a read-only borrow rc=%d\n", (int)rc);
        }
    }
    int32_t off = wasmos_xfer_buffer_map_borrow(borrow, flags);
    if (off < 0) {
        printf("[xfer-borrow] s%d map failed rc=%d\n", (int)scenario, (int)off);
        return;
    }
    uint8_t* w = addr_cast(uint8_t*, off);
    g_window[scenario] = w;
    if (scenario == 1) {
        say(all_equal(w, XB_FILL_RW, XB_BYTES) ? "[xfer-borrow] rw window shows the buffer ok\n"
                                               : "[xfer-borrow] rw window MISSING\n");
        memset(w, XB_FILL_RW_PEER, XB_BYTES);
    } else if (scenario == 2) {
        say(all_equal(w, XB_FILL_RELEASE, XB_BYTES)
                ? "[xfer-borrow] ro window shows the buffer ok\n"
                : "[xfer-borrow] ro window MISSING\n");
        /* A host call that would write into the read-only window. */
        int32_t scratch = wasmos_xfer_buffer_acquire(64);
        int32_t rc = wasmos_xfer_buffer_read(scratch, w, 64, 0);
        if (rc == WASMOS_ERR_KERNEL_BAD_POINTER && all_equal(w, XB_FILL_RELEASE, XB_BYTES)) {
            say("[xfer-borrow] host call into ro window refused ok\n");
        } else {
            printf("[xfer-borrow] host call into ro window rc=%d first=%02x\n",
                   (int)rc,
                   (unsigned)w[0]);
        }
        (void)wasmos_xfer_buffer_release(scratch);
    } else if (scenario == 3) {
        say(all_equal(w, XB_FILL_EXIT, XB_BYTES) ? "[xfer-borrow] exit window shows the buffer ok\n"
                                                 : "[xfer-borrow] exit window MISSING\n");
    } else if (scenario == 4) {
        say("[xfer-borrow] storing into a read-only window\n");
        w[0] = 0x00;
        say("[xfer-borrow] ro store DID NOT TRAP\n");
    }
    (void)wasmos_ipc_send(owner_ep, ep, XB_MSG_MAPPED, 0, scenario, 0, 0, 0);
}

static void peer_check(int32_t ep, int32_t owner_ep, int32_t scenario) {
    const uint8_t* w = g_window[scenario];
    if (scenario == 1) {
        say(!all_equal(w, XB_FILL_RW_PEER, XB_BYTES) ? "[xfer-borrow] unborrow detaches ok\n"
                                                     : "[xfer-borrow] unborrow LEAVES window\n");
    } else if (scenario == 2) {
        say(!all_equal(w, XB_FILL_RELEASE, XB_BYTES) ? "[xfer-borrow] release detaches ok\n"
                                                     : "[xfer-borrow] release LEAVES window\n");
    }
    (void)wasmos_ipc_send(owner_ep, ep, XB_MSG_DONE, 0, scenario, 0, 0, 0);
}

static void peer_owner_exited(void) {
    const uint8_t* w = g_window[3];
    int32_t waited = 0;
    say("[xfer-borrow] peer heard the owner exit\n");
    while (w && all_equal(w, XB_FILL_EXIT, XB_BYTES) && waited < XB_EXIT_WAIT_MS) {
        sleep_ms(XB_EXIT_POLL_MS);
        waited += XB_EXIT_POLL_MS;
    }
    if (w && !all_equal(w, XB_FILL_EXIT, XB_BYTES)) {
        printf("[xfer-borrow] owner exit detaches ok after %d ms\n", (int)waited);
    } else {
        printf("[xfer-borrow] owner exit LEAVES window after %d ms\n", (int)waited);
    }
}

static int run_peer(void) {
    int32_t ep = wasmos_ipc_create_endpoint();
    if (ep < 0) {
        say("[xfer-borrow] peer has no endpoint\n");
        return 1;
    }
    g_wait_set = wasmos_ipc_select_create();
    if (g_wait_set < 0 || wasmos_ipc_select_add(g_wait_set, ep) != 0) {
        say("[xfer-borrow] peer has no select set\n");
        return 1;
    }
    printf("[xfer-borrow] peer ep=%d\n", (int)ep);
    for (;;) {
        if (wasmos_ipc_recv(ep) != 1) {
            say("[xfer-borrow] peer receive failed\n");
            return 1;
        }
        int32_t type = field(WASMOS_IPC_FIELD_TYPE);
        int32_t source = field(WASMOS_IPC_FIELD_SOURCE);
        int32_t scenario = field(WASMOS_IPC_FIELD_ARG0);
        if (scenario < 1 || scenario > 4) {
            continue;
        }
        if (type == XB_MSG_MAP) {
            peer_map(
                ep, source, scenario, field(WASMOS_IPC_FIELD_ARG1), field(WASMOS_IPC_FIELD_ARG2));
        } else if (type == XB_MSG_CHECK) {
            peer_check(ep, source, scenario);
        } else if (type == XB_MSG_EXITING) {
            peer_owner_exited();
            say("[xfer-borrow] peer done\n");
            return 0;
        }
    }
}

/* ---------------------------------------------------------------- owner */

static int32_t g_buffer[5];
static int32_t g_borrow[5];
/* Static, not on the stack: a guest's default stack is 4 KiB, and inlining
 * puts every helper's locals into main's frame. */
static uint8_t g_bytes[XB_BYTES];

static int32_t owner_grant(int32_t peer_ep, int32_t scenario, uint8_t fill, int32_t flags) {
    int32_t bid = wasmos_xfer_buffer_acquire(XB_BYTES);
    if (bid <= 0) {
        printf("[xfer-borrow] s%d acquire failed rc=%d\n", (int)scenario, (int)bid);
        return -1;
    }
    memset(g_bytes, fill, sizeof(g_bytes));
    (void)wasmos_xfer_buffer_write(bid, g_bytes, XB_BYTES, 0);
    int32_t borrow = wasmos_xfer_buffer_borrow(peer_ep, bid, flags);
    if (borrow <= 0) {
        printf("[xfer-borrow] s%d borrow failed rc=%d\n", (int)scenario, (int)borrow);
        (void)wasmos_xfer_buffer_release(bid);
        return -1;
    }
    g_buffer[scenario] = bid;
    g_borrow[scenario] = borrow;
    return borrow;
}

static int owner_send_map(int32_t ep, int32_t peer_ep, int32_t scenario, uint8_t fill,
                          int32_t borrow_rights, int32_t map_flags) {
    int32_t borrow = owner_grant(peer_ep, scenario, fill, borrow_rights);
    if (borrow < 0) {
        return -1;
    }
    return wasmos_ipc_send(peer_ep, ep, XB_MSG_MAP, 0, scenario, borrow, map_flags, 0) == 0 ? 0
                                                                                            : -1;
}

/* What the owner does once the peer has mapped scenario `scenario`. Returns 1
 * when the owner is finished. */
static int owner_on_mapped(int32_t ep, int32_t peer_ep, int32_t scenario) {
    if (scenario == 1) {
        (void)wasmos_xfer_buffer_read(g_buffer[1], g_bytes, XB_BYTES, 0);
        say(all_equal(g_bytes, XB_FILL_RW_PEER, XB_BYTES)
                ? "[xfer-borrow] peer store reaches the owner ok\n"
                : "[xfer-borrow] peer store MISSING at the owner\n");
        (void)wasmos_xfer_buffer_unborrow(g_borrow[1]);
    } else if (scenario == 2) {
        (void)wasmos_xfer_buffer_release(g_buffer[2]);
    } else if (scenario == 3) {
        (void)wasmos_ipc_send(peer_ep, ep, XB_MSG_EXITING, 0, 3, 0, 0, 0);
        say("[xfer-borrow] owner exiting with the borrow granted\n");
        return 1;
    }
    (void)wasmos_ipc_send(peer_ep, ep, XB_MSG_CHECK, 0, scenario, 0, 0, 0);
    return 0;
}

static int run_owner(int32_t peer_ep, int trap) {
    int32_t ep = wasmos_ipc_create_endpoint();
    if (ep < 0) {
        say("[xfer-borrow] owner has no endpoint\n");
        return 1;
    }
    const int32_t ro = WASMOS_BUFFER_GRANT_READ;
    const int32_t rw = WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE;
    if (trap) {
        if (owner_send_map(ep, peer_ep, 4, XB_FILL_TRAP, ro, ro) != 0) {
            return 1;
        }
        say("[xfer-borrow] owner sent the read-only store scenario\n");
        /* The peer dies storing into its window; nothing comes back. Keep the
         * buffer until the peer is gone so its window stays mapped. */
        (void)wasmos_ipc_recv(ep);
        return 0;
    }
    if (owner_send_map(ep, peer_ep, 1, XB_FILL_RW, rw, rw) != 0) {
        return 1;
    }
    for (;;) {
        if (wasmos_ipc_recv(ep) != 1) {
            say("[xfer-borrow] owner receive failed\n");
            return 1;
        }
        int32_t type = field(WASMOS_IPC_FIELD_TYPE);
        int32_t scenario = field(WASMOS_IPC_FIELD_ARG0);
        if (type == XB_MSG_MAPPED) {
            if (owner_on_mapped(ep, peer_ep, scenario)) {
                return 0;
            }
        } else if (type == XB_MSG_DONE) {
            if (scenario == 1) {
                (void)wasmos_xfer_buffer_release(g_buffer[1]);
                (void)owner_send_map(ep, peer_ep, 2, XB_FILL_RELEASE, ro, ro);
            } else if (scenario == 2) {
                (void)owner_send_map(ep, peer_ep, 3, XB_FILL_EXIT, ro, ro);
            }
        }
    }
}

int main(int argc, char** argv) {
    if (argc >= 2 && strcmp(argv[1], "peer") == 0) {
        return run_peer();
    }
    if (argc >= 3 && strcmp(argv[1], "owner") == 0) {
        int trap = argc >= 4 && strcmp(argv[3], "trap") == 0;
        return run_owner(atoi(argv[2]), trap);
    }
    say("usage: xfer_borrow peer | owner <peer-ep> [trap]\n");
    return 2;
}
