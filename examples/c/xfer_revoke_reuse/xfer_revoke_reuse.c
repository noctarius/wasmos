/* xfer_revoke_reuse - a borrow window revoked under its holder keeps its range
 * (docs/architecture/12-dma-transfers.md, "CPU windows").
 *
 * Two instances of this app play the two sides; the test harness starts both
 * from the shell:
 *
 *   xfer_revoke_reuse holder         maps the borrow the lender sends it, and
 *                                    after the lender has released the buffer
 *                                    maps the borrow again (refused), then
 *                                    maps a buffer of its own and reports
 *                                    where it landed and what the old window
 *                                    shows
 *   xfer_revoke_reuse lender <ep>    lends a filled buffer to the holder, then
 *                                    releases it once the holder has mapped it
 *
 * The holder keeps the revoked window's offset, as a service holding a
 * client's buffer between events does. Its own buffer must not be placed over
 * that offset, or the offset would reach the new buffer under the old one's
 * name; the offset must read zeros instead. The holder exits without unmapping
 * the revoked window.
 *
 * The two sides drive each other with one-way messages (lender -> holder MAP;
 * holder -> lender MAPPED; lender releases; lender -> holder CHECK; holder ->
 * lender DONE). Neither side sends and then waits for an answer to that send. */
#include <stdint.h>

#include "stdio.h"
#include "stdlib.h"
#include "string.h"
#include "wasmos/api.h"
#include "wasmos/ipc.h"
#include "wasmos_driver_abi.h"

/* This test's private message types, between two instances of this app. */
#define XR_MSG_MAP 0x7F10    /* lender -> holder: arg0 borrow */
#define XR_MSG_MAPPED 0x7F11 /* holder -> lender */
#define XR_MSG_CHECK 0x7F12  /* lender -> holder: the buffer is released */
#define XR_MSG_DONE 0x7F13   /* holder -> lender */

/* Several pages, so a placement over the old window cannot miss it by luck. */
#define XR_BYTES (16 * 4096)
#define XR_FILL_LENT 0xA5 /* the lent buffer, as the lender wrote it */
#define XR_FILL_OWN 0x5A  /* the holder's own buffer, written through its window */

static void say(const char* line) {
    putsn(line, (int32_t)strlen(line));
}

static int all_equal(const uint8_t* p, uint8_t byte, int32_t len) {
    for (int32_t i = 0; i < len; ++i) {
        if (p[i] != byte) {
            return 0;
        }
    }
    return 1;
}

/* ---------------------------------------------------------------- holder */

static int32_t g_revoked_off = -1;
static int32_t g_borrow = -1;

static void holder_map(int32_t ep, int32_t lender_ep, int32_t borrow) {
    int32_t off =
        wasmos_xfer_buffer_map_borrow(borrow, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE);
    if (off < 0) {
        printf("[xfer-revoke-reuse] borrow map failed rc=%d\n", (int)off);
        return;
    }
    say(all_equal(addr_cast(const uint8_t*, off), XR_FILL_LENT, XR_BYTES)
            ? "[xfer-revoke-reuse] borrow window shows the buffer ok\n"
            : "[xfer-revoke-reuse] borrow window MISSING\n");
    g_revoked_off = off;
    g_borrow = borrow;
    (void)wasmos_ipc_send(lender_ep, ep, XR_MSG_MAPPED, 0, 0, 0, 0, 0);
}

/* The lender has released the lent buffer, which revoked the window at
 * g_revoked_off. */
static void holder_check(void) {
    /* Mapping the revoked borrow again is refused: the offset is not handed
     * out a second time as if the window were live. */
    int32_t again = wasmos_xfer_buffer_map_borrow(
        g_borrow, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE);
    if (again == WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW) {
        say("[xfer-revoke-reuse] map of the revoked borrow refused ok\n");
    } else {
        printf("[xfer-revoke-reuse] map of the revoked borrow rc=%d\n", (int)again);
    }
    int32_t own = wasmos_xfer_buffer_acquire(XR_BYTES);
    if (own <= 0) {
        printf("[xfer-revoke-reuse] acquire failed rc=%d\n", (int)own);
        return;
    }
    int32_t off = wasmos_xfer_buffer_map(own);
    if (off < 0) {
        printf("[xfer-revoke-reuse] own map failed rc=%d\n", (int)off);
        return;
    }
    memset(addr_cast(uint8_t*, off), XR_FILL_OWN, XR_BYTES);
    printf("[xfer-revoke-reuse] revoked window at %d, own window at %d\n",
           (int)g_revoked_off,
           (int)off);
    int overlap = off < g_revoked_off + XR_BYTES && g_revoked_off < off + XR_BYTES;
    say(overlap ? "[xfer-revoke-reuse] own window OVERLAPS the revoked window\n"
                : "[xfer-revoke-reuse] own window clear of the revoked window ok\n");
    say(all_equal(addr_cast(const uint8_t*, g_revoked_off), 0x00, XR_BYTES)
            ? "[xfer-revoke-reuse] revoked window reads zeros ok\n"
            : "[xfer-revoke-reuse] revoked window reads FOREIGN bytes\n");
    (void)wasmos_xfer_buffer_unmap(own);
    (void)wasmos_xfer_buffer_release(own);
}

static int run_holder(void) {
    int32_t ep = wasmos_ipc_create_endpoint();
    if (ep < 0) {
        say("[xfer-revoke-reuse] holder has no endpoint\n");
        return 1;
    }
    printf("[xfer-revoke-reuse] holder ep=%d\n", (int)ep);
    for (;;) {
        wasmos_ipc_message_t m;
        if (wasmos_ipc_recv_message(ep, &m) != 1) {
            say("[xfer-revoke-reuse] holder receive failed\n");
            return 1;
        }
        int32_t type = m.type;
        int32_t source = m.source;
        if (type == XR_MSG_MAP) {
            holder_map(ep, source, m.arg0);
        } else if (type == XR_MSG_CHECK) {
            holder_check();
            (void)wasmos_ipc_send(source, ep, XR_MSG_DONE, 0, 0, 0, 0, 0);
            /* Exits holding the revoked window: the reap forgets it. */
            say("[xfer-revoke-reuse] holder done\n");
            return 0;
        }
    }
}

/* ---------------------------------------------------------------- lender */

/* Static, not on the stack: a guest's default stack is 4 KiB. */
static uint8_t g_bytes[XR_BYTES];

static int run_lender(int32_t holder_ep) {
    int32_t ep = wasmos_ipc_create_endpoint();
    if (ep < 0) {
        say("[xfer-revoke-reuse] lender has no endpoint\n");
        return 1;
    }
    int32_t bid = wasmos_xfer_buffer_acquire(XR_BYTES);
    if (bid <= 0) {
        printf("[xfer-revoke-reuse] lender acquire failed rc=%d\n", (int)bid);
        return 1;
    }
    memset(g_bytes, XR_FILL_LENT, sizeof(g_bytes));
    (void)wasmos_xfer_buffer_write(bid, g_bytes, XR_BYTES, 0);
    int32_t borrow = wasmos_xfer_buffer_borrow(
        holder_ep, bid, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE);
    if (borrow <= 0) {
        printf("[xfer-revoke-reuse] borrow failed rc=%d\n", (int)borrow);
        return 1;
    }
    if (wasmos_ipc_send(holder_ep, ep, XR_MSG_MAP, 0, borrow, 0, 0, 0) != 0) {
        say("[xfer-revoke-reuse] lender could not reach the holder\n");
        return 1;
    }
    for (;;) {
        wasmos_ipc_message_t m;
        if (wasmos_ipc_recv_message(ep, &m) != 1) {
            say("[xfer-revoke-reuse] lender receive failed\n");
            return 1;
        }
        int32_t type = m.type;
        if (type == XR_MSG_MAPPED) {
            /* The release revokes the holder's window before it returns. */
            (void)wasmos_xfer_buffer_release(bid);
            (void)wasmos_ipc_send(holder_ep, ep, XR_MSG_CHECK, 0, 0, 0, 0, 0);
        } else if (type == XR_MSG_DONE) {
            say("[xfer-revoke-reuse] lender done\n");
            return 0;
        }
    }
}

int main(int argc, char** argv) {
    if (argc >= 2 && strcmp(argv[1], "holder") == 0) {
        return run_holder();
    }
    if (argc >= 3 && strcmp(argv[1], "lender") == 0) {
        return run_lender(atoi(argv[2]));
    }
    say("usage: xfer_revoke_reuse holder | lender <holder-ep>\n");
    return 2;
}
