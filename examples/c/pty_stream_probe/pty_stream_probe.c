/* pty_stream_probe - a vt pseudo slot's master that drains its output ring
 * slowly, and the child it runs on the slot
 * (docs/architecture/19-virtual-terminal.md, "Pseudo Slots").
 *
 *   pty_stream_probe [lines]
 *
 * The master opens a pseudo slot. The vt must refuse (PTY_BAD_STREAM) a ring
 * in a buffer pages larger than the ring. The master then attaches a byte
 * ring of RING_CAPACITY bytes it owns and lends the vt READ|WRITE with its
 * doorbell granted to the vt (VT_PTY_STREAM_REQ). The vt must refuse that
 * slot a doorbell that is the vt's own notification endpoint (the reply's
 * arg0), and a second slot the master opens the first slot's ring; the
 * master closes the second slot again, and the burst below then runs through
 * a ring whose window outlived it. It sets the slot's window size: first one the vt must refuse (0
 * columns), then WIN_COLS x WIN_ROWS. It then starts itself on the
 * slot as the child ("child <lines>"), which reads its window size
 * (VT_IPC_GET_WINSIZE_REQ) and prints it, then `lines` numbered lines and an
 * end line, as fast as it can.
 *
 * The master takes at most DRAIN_STEP bytes from the ring per DRAIN_MS, far
 * slower than the child writes, so the ring is full most of the time and the
 * vt holds the rest back until the master's reads make room: a read that finds
 * the vt waiting for room rings the vt's notification endpoint (the STREAM
 * reply's arg0). It counts the reads that found the ring full. When the child
 * has exited and its end line arrived, the master prints one line to its own
 * terminal and exits 0 if every line arrived once, in order, with no drop
 * report from the vt, and the child read the size the master set:
 *
 *   [pty-stream] ok lines <n> bytes <n> winsize <c>x<r> full <n> refused <n>
 *   [pty-stream] FAIL <what> ...
 *
 * The bytes counted are the ring's: the vt translates each "\n" to "\r\n"
 * (ONLCR). */
#include <stddef.h>
#include <stdint.h>

#include "stdio.h"
#include "stdlib.h"
#include "string.h"
#include "wasmos/api.h"
#include "wasmos/libsys.h"
#include "wasmos/ringbuf.h"
#include "wasmos/startup.h"
#include "wasmos/vt_pty.h"
#include "wasmos_driver_abi.h"

#define PROBE_PATH "/examples/probes/pty_stream_probe.wap"
#define DEFAULT_LINES 512u
#define MAX_LINES 4096u
/* The child's line: "L<5 digits> " and FILLER, 64 bytes with its "\n". */
#define FILLER "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456"

#define RING_CAPACITY 1024u
#define DRAIN_STEP 128u
#define DRAIN_MS 1
#define DEADLINE_MS 60000

#define WIN_COLS 100u
#define WIN_ROWS 30u

/* The streams the vt must refuse before the real one (master_refusals). */
#define REFUSALS 3u

/* The ring buffer of the first refusal: pages past what its ring needs. */
#define BIG_RING_BUFFER_BYTES (3u * VT_PTY_PAGE_BYTES)

/* The control buffer: the stream and window-size descriptors. */
#define CTL_STREAM_OFF 0
#define CTL_WINSIZE_OFF 64
#define CTL_BYTES 128

/* The spawn buffer: the descriptor, the path, the arguments. */
#define SPAWN_PATH_OFF ((uint32_t)sizeof(wasmos_spawn_watch_desc_t))

static wasmos_sys_event_loop_t g_loop;
static wasmos_sys_svc_watch_set_t g_watches;
static wasmos_sys_svc_watch_t g_vt_watch;
static wasmos_sys_timer_t g_drain_timer;
static wasmos_sys_timer_t g_deadline;
static int32_t g_ep = -1;
static int32_t g_proc_ep = -1;
static int32_t g_vt_ep = -1;
static volatile int g_done;
static int g_status = 1;

/* ---- the child ---------------------------------------------------------- */

static uint32_t g_child_lines;

static void child_print_lines(void) {
    for (uint32_t i = 0; i < g_child_lines; ++i) {
        printf("L%05u %s\n", (unsigned)i, FILLER);
    }
    printf("END %u\n", (unsigned)g_child_lines);
    g_status = 0;
    g_done = 1;
}

static void child_on_winsize(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if (msg->type == VT_IPC_RESP) {
        printf("winsize %ux%u\n", (unsigned)msg->arg0, (unsigned)msg->arg1);
    } else {
        printf("winsize error %d\n", (int)msg->arg0);
    }
    child_print_lines();
}

static void child_on_vt(void* user, wasmos_sys_svc_watch_t* watch, int32_t endpoint) {
    (void)user;
    wasmos_sys_svc_watch_stop(watch);
    g_vt_ep = endpoint;
    if (wasmos_sys_intent_send(
            &g_loop, g_vt_ep, g_ep, VT_IPC_GET_WINSIZE_REQ, 0, 0, 0, 0, child_on_winsize, 0, 0) !=
        0) {
        printf("winsize error send\n");
        child_print_lines();
    }
}

/* ---- the master --------------------------------------------------------- */

static int32_t g_slot = -1;
static int32_t g_ctl_bid = -1;
static int32_t g_ring_bid = -1;
static int32_t g_spawn_bid = -1;
static int32_t g_bell = -1;
static int32_t g_vt_bell = -1;
static wasmos_ringbuf_t g_ring;
static uint32_t g_lines;
static int32_t g_shell_pid;
static int g_child_exited;
static int g_draining;
static int32_t g_big_bid = -1;
static int32_t g_second_slot = -1;
static uint32_t g_refused;

/* What the stream carried. */
static uint32_t g_bytes;
static uint32_t g_full;
static uint32_t g_next;
static uint32_t g_out_of_order;
static int g_end_seen;
static uint32_t g_end_count;
static int g_drop_report;
static unsigned g_seen_cols;
static unsigned g_seen_rows;
static char g_line[160];
static uint32_t g_line_len;

static void master_finish(const char* why) {
    if (g_done) {
        return;
    }
    if (why) {
        printf("[pty-stream] FAIL %s (slot %d)\n", why, (int)g_slot);
        g_status = 1;
    } else if (g_out_of_order != 0 || g_next != g_lines || g_end_count != g_lines ||
               g_drop_report) {
        printf("[pty-stream] FAIL stream lines %u of %u, out of order %u, end %u, drop report "
               "%d\n",
               (unsigned)g_next,
               (unsigned)g_lines,
               (unsigned)g_out_of_order,
               (unsigned)g_end_count,
               g_drop_report);
        g_status = 1;
    } else if (g_refused != REFUSALS) {
        printf("[pty-stream] FAIL refused %u of %u streams\n",
               (unsigned)g_refused,
               (unsigned)REFUSALS);
        g_status = 1;
    } else if (g_seen_cols != WIN_COLS || g_seen_rows != WIN_ROWS) {
        printf("[pty-stream] FAIL winsize %ux%u, set %ux%u\n",
               g_seen_cols,
               g_seen_rows,
               (unsigned)WIN_COLS,
               (unsigned)WIN_ROWS);
        g_status = 1;
    } else {
        printf("[pty-stream] ok lines %u bytes %u winsize %ux%u full %u refused %u\n",
               (unsigned)g_lines,
               (unsigned)g_bytes,
               g_seen_cols,
               g_seen_rows,
               (unsigned)g_full,
               (unsigned)g_refused);
        g_status = 0;
    }
    g_done = 1;
}

static void master_line(void) {
    g_line[g_line_len] = '\0';
    if (g_line_len > 0 && g_line[g_line_len - 1] == '\r') {
        g_line[--g_line_len] = '\0';
    }
    if (g_line[0] == 'L' && g_line_len > 6) {
        uint32_t n = (uint32_t)strtol(g_line + 1, 0, 10);
        if (n != g_next) {
            g_out_of_order++;
        }
        g_next = n + 1u;
    } else if (strncmp(g_line, "winsize ", 8) == 0) {
        const char* p = g_line + 8;
        g_seen_cols = (unsigned)strtol(p, 0, 10);
        const char* x = strchr(p, 'x');
        g_seen_rows = x ? (unsigned)strtol(x + 1, 0, 10) : 0u;
    } else if (strncmp(g_line, "END ", 4) == 0) {
        g_end_seen = 1;
        g_end_count = (uint32_t)strtol(g_line + 4, 0, 10);
    } else if (strstr(g_line, "dropped]") != 0) {
        g_drop_report = 1;
    }
    g_line_len = 0;
}

static void master_take(const uint8_t* bytes, uint32_t n) {
    g_bytes += n;
    for (uint32_t i = 0; i < n; ++i) {
        if (bytes[i] == '\n') {
            master_line();
        } else if (g_line_len + 1u < sizeof(g_line)) {
            g_line[g_line_len++] = (char)bytes[i];
        }
    }
}

static void master_drain(void* user);

/* One step of the slow drain: at most DRAIN_STEP bytes, then the vt's wait
 * for room answered, and the next step DRAIN_MS later while the ring holds
 * more. The doorbell starts a drain that is not running. */
static void master_drain(void* user) {
    uint8_t chunk[DRAIN_STEP];
    (void)user;
    if (wasmos_ringbuf_used(&g_ring) == RING_CAPACITY) {
        g_full++;
    }
    uint32_t n = wasmos_ringbuf_read(&g_ring, chunk, sizeof(chunk));
    master_take(chunk, n);
    if (g_vt_bell >= 0 && wasmos_ringbuf_space_waiter(&g_ring)) {
        (void)wasmos_ipc_notify(g_vt_bell);
    }
    if (wasmos_ringbuf_used(&g_ring) != 0) {
        g_draining = 1;
        (void)wasmos_sys_event_loop_add_timer(&g_loop, &g_drain_timer, DRAIN_MS, master_drain, 0);
        return;
    }
    g_draining = 0;
    if (g_end_seen && g_child_exited) {
        master_finish(0);
    }
}

static void master_on_bell(void* user) {
    (void)user;
    if (!g_draining) {
        master_drain(0);
    }
}

static void master_on_child_exited(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if (msg->arg0 != g_shell_pid) {
        return;
    }
    g_child_exited = 1;
    if (msg->arg1 != 0) {
        master_finish("child exit status");
        return;
    }
    if (g_end_seen && !g_draining) {
        master_finish(0);
    }
}

static void master_on_spawned(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if (msg->type != PROC_IPC_RESP) {
        master_finish("spawn");
        return;
    }
    g_shell_pid = msg->arg0;
}

static void master_spawn(void) {
    char count[16];
    int count_len = snprintf(count, sizeof(count), "%u", (unsigned)g_lines);
    static const char path[] = PROBE_PATH;
    static const char child[] = "child";
    const uint32_t path_len = (uint32_t)(sizeof(path) - 1u);
    const uint32_t args_off = SPAWN_PATH_OFF + path_len;
    const uint32_t args_len = (uint32_t)sizeof(child) + (uint32_t)count_len + 1u;
    wasmos_spawn_watch_desc_t desc;
    memset(&desc, 0, sizeof(desc));
    desc.version = SPAWN_WATCH_DESC_VERSION;
    desc.notify_endpoint = (uint32_t)g_ep;
    desc.tty = (uint32_t)g_slot + 1u;
    desc.path_off = SPAWN_PATH_OFF;
    desc.path_len = path_len;
    desc.args_off = args_off;
    desc.args_len = args_len;
    const int32_t size = (int32_t)(args_off + args_len);
    g_spawn_bid = wasmos_xfer_buffer_acquire(size);
    if (g_spawn_bid <= 0 ||
        wasmos_xfer_buffer_write(g_spawn_bid, &desc, (int32_t)sizeof(desc), 0) != 0 ||
        wasmos_xfer_buffer_write(g_spawn_bid, path, (int32_t)path_len, (int32_t)SPAWN_PATH_OFF) !=
            0 ||
        wasmos_xfer_buffer_write(g_spawn_bid, child, (int32_t)sizeof(child), (int32_t)args_off) !=
            0 ||
        wasmos_xfer_buffer_write(
            g_spawn_bid, count, count_len + 1, (int32_t)(args_off + (uint32_t)sizeof(child))) !=
            0 ||
        wasmos_xfer_buffer_borrow(
            g_proc_ep, g_spawn_bid, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE) < 0 ||
        wasmos_sys_intent_send(&g_loop,
                               g_proc_ep,
                               g_ep,
                               PROC_IPC_SPAWN_WATCHED,
                               g_spawn_bid,
                               0,
                               size,
                               0,
                               master_on_spawned,
                               0,
                               0) != 0) {
        master_finish("spawn send");
    }
}

typedef void (*reply_fn)(void* user, const wasmos_ipc_message_t* msg);

static int master_send_winsize(uint16_t cols, uint16_t rows, reply_fn on_reply) {
    vt_pty_winsize_t ws = {(uint32_t)g_slot, cols, rows};
    return wasmos_xfer_buffer_write(g_ctl_bid, &ws, (int32_t)sizeof(ws), CTL_WINSIZE_OFF) == 0 &&
           wasmos_sys_intent_send(&g_loop,
                                  g_vt_ep,
                                  g_ep,
                                  VT_PTY_WINSIZE_REQ,
                                  g_ctl_bid,
                                  CTL_WINSIZE_OFF,
                                  (int32_t)sizeof(ws),
                                  0,
                                  on_reply,
                                  0,
                                  0) == 0;
}

static void master_on_winsize(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if (msg->type != VT_IPC_RESP) {
        master_finish("VT_PTY_WINSIZE");
        return;
    }
    master_spawn();
}

static void master_on_bad_winsize(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if (msg->type != VT_IPC_ERROR || msg->arg0 != WASMOS_ERR_VT_PTY_BAD_WINSIZE) {
        master_finish("a window of 0 columns was not refused");
        return;
    }
    if (!master_send_winsize(WIN_COLS, WIN_ROWS, master_on_winsize)) {
        master_finish("VT_PTY_WINSIZE send");
    }
}

/* Send VT_PTY_STREAM for `slot` naming ring buffer `ring` of `ring_bytes`
 * and `doorbell`. */
static int master_send_stream(int32_t slot, int32_t ring, uint32_t ring_bytes, int32_t doorbell,
                              reply_fn on_reply) {
    vt_pty_stream_t desc = {VT_PTY_STREAM_VERSION, (uint32_t)slot, ring, ring_bytes, doorbell};
    return wasmos_xfer_buffer_write(g_ctl_bid, &desc, (int32_t)sizeof(desc), CTL_STREAM_OFF) == 0 &&
           wasmos_sys_intent_send(&g_loop,
                                  g_vt_ep,
                                  g_ep,
                                  VT_PTY_STREAM_REQ,
                                  g_ctl_bid,
                                  CTL_STREAM_OFF,
                                  (int32_t)sizeof(desc),
                                  0,
                                  on_reply,
                                  0,
                                  0) == 0;
}

/* Whether `msg` is the refusal every refused stream answers with. */
static int master_refused(const wasmos_ipc_message_t* msg) {
    if (msg->type == VT_IPC_ERROR && msg->arg0 == WASMOS_ERR_VT_PTY_BAD_STREAM) {
        g_refused++;
        return 1;
    }
    return 0;
}

static void master_on_second_closed(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if (msg->type != VT_IPC_RESP) {
        master_finish("VT_PTY_CLOSE of the second slot");
        return;
    }
    if (!master_send_winsize(0, WIN_ROWS, master_on_bad_winsize)) {
        master_finish("VT_PTY_WINSIZE send");
    }
}

/* The second slot was refused the first slot's ring; closing it must leave
 * that ring mapped for the first. */
static void master_on_shared_ring(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if (!master_refused(msg)) {
        master_finish("a second slot was given the first slot's ring");
        return;
    }
    if (wasmos_sys_intent_send(&g_loop,
                               g_vt_ep,
                               g_ep,
                               VT_PTY_CLOSE_REQ,
                               g_second_slot,
                               0,
                               0,
                               0,
                               master_on_second_closed,
                               0,
                               0) != 0) {
        master_finish("VT_PTY_CLOSE send");
    }
}

static void master_on_second_open(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if (msg->type != VT_IPC_RESP) {
        master_finish("VT_PTY_OPEN of the second slot");
        return;
    }
    g_second_slot = msg->arg0;
    if (!master_send_stream(g_second_slot,
                            g_ring_bid,
                            wasmos_ringbuf_bytes_for(RING_CAPACITY),
                            g_bell,
                            master_on_shared_ring)) {
        master_finish("VT_PTY_STREAM send");
    }
}

/* The slot named the vt's own notification endpoint as its doorbell: refused,
 * and the slot keeps the stream attached before. */
static void master_on_foreign_bell(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if (!master_refused(msg)) {
        master_finish("the vt's own endpoint was taken as the doorbell");
        return;
    }
    if (wasmos_sys_intent_send(
            &g_loop, g_vt_ep, g_ep, VT_PTY_OPEN_REQ, 0, 0, 0, 0, master_on_second_open, 0, 0) !=
        0) {
        master_finish("VT_PTY_OPEN send");
    }
}

static void master_on_stream(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if (msg->type != VT_IPC_RESP) {
        master_finish("VT_PTY_STREAM");
        return;
    }
    g_vt_bell = msg->arg0;
    if (!master_send_stream(g_slot,
                            g_ring_bid,
                            wasmos_ringbuf_bytes_for(RING_CAPACITY),
                            g_vt_bell,
                            master_on_foreign_bell)) {
        master_finish("VT_PTY_STREAM send");
    }
}

static void master_on_big_ring(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if (!master_refused(msg)) {
        master_finish("a ring in a buffer larger than it was taken");
        return;
    }
    (void)wasmos_xfer_buffer_release(g_big_bid);
    g_big_bid = -1;
    if (!master_send_stream(g_slot,
                            g_ring_bid,
                            wasmos_ringbuf_bytes_for(RING_CAPACITY),
                            g_bell,
                            master_on_stream)) {
        master_finish("VT_PTY_STREAM send");
    }
}

/* The refusals before the real stream: a valid ring in a buffer pages larger
 * than it, lent READ|WRITE. */
static void master_refusals(void) {
    const uint32_t region = wasmos_ringbuf_bytes_for(RING_CAPACITY);
    wasmos_ringbuf_t big;
    g_big_bid = wasmos_xfer_buffer_acquire((int32_t)BIG_RING_BUFFER_BYTES);
    int32_t off = g_big_bid > 0 ? wasmos_xfer_buffer_map(g_big_bid) : -1;
    if (off < 0 || wasmos_ringbuf_init(&big, (void*)(uintptr_t)off, region, RING_CAPACITY) != 0 ||
        wasmos_xfer_buffer_borrow(
            g_vt_ep, g_big_bid, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE) < 0) {
        master_finish("the large ring buffer");
        return;
    }
    if (!master_send_stream(g_slot, g_big_bid, region, g_bell, master_on_big_ring)) {
        master_finish("VT_PTY_STREAM send");
    }
}

/* The control buffer, the ring and the doorbell, then VT_PTY_STREAM. Every
 * buffer is the master's and lent to the vt for the slot's life. */
static void master_attach(void) {
    const uint32_t region = wasmos_ringbuf_bytes_for(RING_CAPACITY);
    uint32_t bell = 0;
    g_ctl_bid = wasmos_xfer_buffer_acquire(CTL_BYTES);
    g_ring_bid = wasmos_xfer_buffer_acquire((int32_t)region);
    if (g_ctl_bid <= 0 || g_ring_bid <= 0 ||
        wasmos_xfer_buffer_borrow(g_vt_ep, g_ctl_bid, WASMOS_BUFFER_GRANT_READ) < 0) {
        master_finish("buffers");
        return;
    }
    int32_t off = wasmos_xfer_buffer_map(g_ring_bid);
    if (off < 0 ||
        wasmos_ringbuf_init(&g_ring, (void*)(uintptr_t)off, region, RING_CAPACITY) != 0 ||
        wasmos_xfer_buffer_borrow(
            g_vt_ep, g_ring_bid, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE) < 0) {
        master_finish("ring");
        return;
    }
    if (wasmos_ipc_notification_create(&bell) != 0) {
        master_finish("doorbell");
        return;
    }
    g_bell = (int32_t)bell;
    if (wasmos_ipc_notify_grant(g_bell, g_vt_ep) != 0 ||
        wasmos_sys_event_loop_add_doorbell(&g_loop, g_bell, master_on_bell, 0) != 0) {
        master_finish("doorbell");
        return;
    }
    master_refusals();
}

static void master_on_open(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if (msg->type != VT_IPC_RESP) {
        master_finish("VT_PTY_OPEN");
        return;
    }
    g_slot = msg->arg0;
    master_attach();
}

static void master_on_vt(void* user, wasmos_sys_svc_watch_t* watch, int32_t endpoint) {
    (void)user;
    wasmos_sys_svc_watch_stop(watch);
    g_vt_ep = endpoint;
    if (wasmos_sys_intent_send(
            &g_loop, g_vt_ep, g_ep, VT_PTY_OPEN_REQ, 0, 0, 0, 0, master_on_open, 0, 0) != 0) {
        master_finish("VT_PTY_OPEN send");
    }
}

static void on_vt_watch_failed(void* user, wasmos_sys_svc_watch_t* watch, int32_t status) {
    (void)user;
    (void)watch;
    printf("[pty-stream] FAIL vt watch %d\n", (int)status);
    g_done = 1;
}

static void on_deadline(void* user) {
    (void)user;
    if (g_child_lines != 0) {
        g_done = 1;
        return;
    }
    printf("[pty-stream] deadline: bytes %u lines %u end %d exited %d full %u\n",
           (unsigned)g_bytes,
           (unsigned)g_next,
           g_end_seen,
           g_child_exited,
           (unsigned)g_full);
    master_finish("deadline");
}

static void on_unclaimed(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    (void)msg;
}

int main(int argc, char** argv) {
    const int is_child = argc >= 2 && strcmp(argv[1], "child") == 0;
    const char* count = is_child ? (argc >= 3 ? argv[2] : 0) : (argc >= 2 ? argv[1] : 0);
    uint32_t lines = count ? (uint32_t)strtol(count, 0, 10) : DEFAULT_LINES;
    if (lines == 0 || lines > MAX_LINES) {
        printf("[pty-stream] usage: pty_stream_probe [lines 1..%u]\n", (unsigned)MAX_LINES);
        return 1;
    }
    g_proc_ep = wasmos_startup_proc_endpoint();
    g_ep = wasmos_ipc_create_endpoint();
    if (g_proc_ep < 0 || g_ep < 0) {
        printf("[pty-stream] FAIL setup\n");
        return 1;
    }
    wasmos_sys_event_loop_init(&g_loop, g_ep, 0x100);
    if (g_loop.select_id <= 0) {
        printf("[pty-stream] FAIL select set\n");
        return 1;
    }
    (void)wasmos_sys_event_set_default(&g_loop, on_unclaimed, 0);
    if (wasmos_sys_svc_watch_set_init(&g_watches, &g_loop, g_proc_ep) != 0) {
        printf("[pty-stream] FAIL watch set\n");
        return 1;
    }
    memset(&g_vt_watch, 0, sizeof(g_vt_watch));
    if (is_child) {
        g_child_lines = lines;
    } else {
        g_lines = lines;
        (void)wasmos_sys_event_register(&g_loop, PROC_IPC_CHILD_EXITED, master_on_child_exited, 0);
    }
    if (wasmos_sys_svc_watch_start(&g_watches,
                                   &g_vt_watch,
                                   "vt",
                                   DEADLINE_MS,
                                   is_child ? child_on_vt : master_on_vt,
                                   on_vt_watch_failed,
                                   0) != 0) {
        printf("[pty-stream] FAIL vt watch\n");
        return 1;
    }
    (void)wasmos_sys_event_loop_add_timer(&g_loop, &g_deadline, DEADLINE_MS, on_deadline, 0);
    while (!g_done) {
        (void)wasmos_sys_event_loop_poll(&g_loop, 8);
    }
    /* The slot closes as this process ends (doc 19, "Close"). */
    return g_status;
}
