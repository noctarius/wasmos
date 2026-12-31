/* vt_main.c - virtual terminal service: owns the slot table (vt_slots.h),
 * each text slot a libterm terminal (wasmos/libterm.h, libterm.wlp) and each
 * pseudo slot an output stream its master consumes (vt_stream.h);
 * decodes every keyboard event
 * for the system (the single keymap decoder); and renders the visible slot
 * through the "fb" framebuffer driver.  Slot vt-0 belongs to the gfx
 * compositor: for that slot the vt forwards decoded keys (VT_IPC_KEY_FORWARD)
 * and visibility changes (VT_IPC_VIS_NOTIFY) instead of painting text itself.
 *
 * Output does not arrive over IPC.  The kernel publishes the kernel log and
 * every process's console output into the vt's console ring, tagged with the
 * writer's controlling slot; the vt merges each slot's stream (vt_outmux.h),
 * renders it, and owns COM1 for the serial-bound slot.  See the console-ring
 * comment below.
 *
 * IPC surface, as served by the loop in initialize().  The slot model, the
 * reader/writer registration rules and the role of slot 0 and slot 1 are
 * documented in vt_types.h; opcode values and request packing come from
 * abi/opcodes.yaml.  Replies carry only two payload words (arg0, arg1):
 *
 *   VT_IPC_SERIAL_INPUT_REQ  1-4 bytes from the serial driver, arg0[27:24] =
 *                          count; they enter the serial-bound slot's line
 *                          discipline.  Not acknowledged.
 *   VT_IPC_READ_REQ        arg0=slot.  RESP arg0=0 with arg1=the byte, or
 *                          arg0=1 with arg1=0 when the queue is empty (a
 *                          non-blocking poll, not a wait).  The first caller
 *                          claims the slot's reader role.
 *   VT_IPC_SET_ATTR_REQ    arg0=fg, arg1=bg, arg2=attr (low byte of each); a
 *                          colour is a palette index 0..15 in ANSI order
 *                          (wasmos/term_cell.h), one above 15 is ignored, and
 *                          of attr only bit 0 (bold) is honoured, which draws
 *                          colours 0-7 in their bright variants.  RESP arg0=0.
 *   VT_IPC_SWITCH_TTY      arg0=slot.  RESP arg0=the new switch generation,
 *                          arg1=the now-visible slot.
 *   VT_IPC_GET_ACTIVE_TTY  RESP arg0=switch generation, arg1=visible slot.
 *   VT_IPC_REGISTER_WRITER arg0=slot.  RESP arg0=switch generation, arg1=slot.
 *   VT_IPC_SET_MODE_REQ    arg0=VT_INPUT_MODE_* bits (other bits are masked
 *                          off).  RESP arg0=the mode applied, arg1=the slot.
 *   VT_IPC_BIND_SERIAL_REQ arg0=slot (>= 1).  Moves the serial console to that
 *                          slot, independently of the visible one.  RESP
 *                          arg0=the bound slot.
 *   VT_IPC_GET_WINSIZE_REQ no arguments.  RESP arg0=columns, arg1=rows of the
 *                          sender's controlling slot (vt_slot_winsize);
 *                          ERROR WASMOS_ERR_VT_NO_TTY_FOR_SOURCE for a sender
 *                          with no controlling slot the vt holds, or one on
 *                          the GUI slot.
 *   VT_PTY_*               a pseudo slot's master protocol (vt_slots.h,
 *                          wasmos/vt_pty.h).
 *
 * Every failure answers VT_IPC_ERROR with arg0 set to a packed vt-domain code
 * from abi/errors.yaml, including an unrecognised opcode
 * (WASMOS_ERR_VT_UNSUPPORTED_REQUEST).  A request that arrives with request_id 0
 * or from a negative source is never answered, since there is nowhere to reply
 * to. */
#include <stddef.h>
#include <stdint.h>
#include "stdio.h"
#include "wasmos/api.h"
#include "wasmos/ipc.h"
#include "wasmos/libsys.h"
#include "wasmos/startup.h"
#include "wasmos/ringbuf.h"
#include "wasmos/vt_pty.h"
#include "wasmos_driver_abi.h"
#include "vt_types.h"
#include "vt_outmux.h"
#include "vt_ldisc.h"
#include "vt_slots.h"
#include "vt_keymap.h"
#include "vt_keys.h"
#include "termline.h"
#include "vt_keymap_load.h"
#include "vt_sysfs.h"
#include "vt_ttydev.h"
#include "wasmos/libterm.h"

#ifndef WASMOS_TRACE
#define WASMOS_TRACE 0
#endif

static int32_t g_vt_ep = -1;
static int32_t g_kbd_ep = -1;
static int32_t g_fb_ep = -1;
static vt_slots_t g_slots;
/* The system console slot: kernel klog drains here and it is the default visible
 * and serial-bound slot.  vt-0 is the GUI slot (the compositor), never a text
 * console, which is why the console cannot be slot 0
 * (docs/architecture/19-virtual-terminal.md, slot model). */
#define VT_KLOG_TTY 1u
static uint32_t g_active_tty = VT_KLOG_TTY;
/* Slot bound to the serial console: RX from the serial driver is injected here,
 * regardless of which slot is visible.  Defaults to the system console and moves
 * only on VT_IPC_BIND_SERIAL_REQ, never on a visible-slot switch. */
static uint32_t g_serial_tty = VT_KLOG_TTY;
static int32_t g_serial_in_ep = -1;
static int32_t g_fs_ep = -1;

/* The vt's one receive pump: a libsys event loop on g_vt_ep. Replies to the
 * vt's own requests are loop intents, and the four peers it depends on are
 * service-name watches (fb, kbd, sin, fs.vfs) that report each peer when it
 * registers and again when a restarted one registers anew. Everything else is
 * client traffic, handled by vt_on_message as the loop's default.
 *
 * Intent request ids start at VT_LOOP_REQ_BASE because clients' requests share
 * this endpoint and are matched against pending intents first; the base keeps
 * the two id spaces apart. */
#define VT_LOOP_REQ_BASE 0x7E000000
static wasmos_sys_event_loop_t g_loop;
static wasmos_sys_svc_watch_set_t g_watches;
static wasmos_sys_svc_watch_t g_watch_fb;
static wasmos_sys_svc_watch_t g_watch_kbd;
static wasmos_sys_svc_watch_t g_watch_sin;
static wasmos_sys_svc_watch_t g_watch_fs;
/* sysfs (docs/architecture/40-sysfs.md, "`tty`" and "`tty/`"): vt owns the
 * STREAM devices/char/tty (/dev/tty) and the slot table's subtree tty/
 * (vt_sysfs.h) through the libsys owner helper, on an endpoint of its own (the
 * helper's loop serves nothing but the owner). g_vt_ep's select set also
 * watches g_sysfs_ep, so the main loop's park wakes for it and the owner loop
 * is drained after every poll. */
#define VT_SYSFS_LOOP_REQ_BASE 0x7D000000
static int32_t g_sysfs_ep = -1;
static wasmos_sys_event_loop_t g_sysfs_loop;
static wasmos_sys_sysfs_owner_t g_sysfs_owner;
static vt_ttydevs_t g_ttydevs;
static uint32_t g_switch_generation = 1;
static uint8_t g_switch_barrier = 0;
/* The modifiers held and the character each held key typed (vt_keys.h). */
static vt_keys_t g_keys;
static uint16_t g_vt_cols = VT_COLS_DEFAULT;
static uint16_t g_vt_rows = VT_ROWS_DEFAULT;

/* Console ring: the VT owns an SPSC ring overlaid on an xfer buffer, and the
 * kernel publishes into it, as slot-tagged records, both the kernel log
 * (VT_CONSOLE_SLOT_KLOG, drained into VT_KLOG_TTY) and every process's console
 * output (tagged with its controlling slot).  The main loop drains after every
 * wake of the event loop, and the kernel's VT_IPC_KLOG_NOTIFY doorbell is one
 * such wake, so pending output is drained even when nothing else happens.
 *
 * Registering the ring also hands COM1 to the VT: the kernel stops transmitting
 * what it publishes, and the VT writes the serial-bound slot's output stream
 * through wasmos_serial_owner_write.  A process writing to its own slot waits
 * while the ring is full, and is woken by wasmos_console_ring_consumed after
 * each drain; kernel log the ring cannot take is transmitted by the kernel
 * directly, so a full ring can reorder kernel log on serial but loses none.
 * Sized for a boot-time log burst between two VT wakes. */
#define VT_KLOG_RING_CAPACITY 16384u /* SPSC data capacity (power of two) */
/* Bytes a drain consumes between two wasmos_console_ring_consumed reports. */
#define VT_KLOG_CONSUMED_REPORT_BYTES 4096u
static wasmos_ringbuf_t g_klog_ring;
static int32_t g_klog_ring_ready = 0;

/* Serial-bound slot output not yet handed to wasmos_serial_owner_write.  Flushed
 * when full and once per main-loop iteration, so a burst costs one host call
 * per buffer rather than one per byte. */
static uint8_t g_serial_out[512];
static uint32_t g_serial_out_len = 0;

/* Bulk grid blit: a transfer buffer the vt owns holding the visible slot's
 * cell grid, granted READ to the framebuffer driver.  Every repaint copies the
 * slot's grid into it and sends one FBTEXT_IPC_BLIT_GRID_REQ: it is the only
 * way cells reach the driver, since a cell (two colour words and its
 * attributes, wasmos/term_cell.h) does not fit four argument words and one IPC
 * per cell storms the driver's queue.  Sized for the maximum grid
 * (VT_BLIT_MAX_CELLS cells of 16 bytes, 160 KiB) so it survives any geometry;
 * it is mapped into the vt's linear memory as a window. */
#define VT_BLIT_MAX_CELLS ((uint32_t)VT_MAX_COLS * (uint32_t)VT_MAX_ROWS)
static fbtext_blit_cell_t* g_blit_grid = 0; /* VT-side mapped write pointer */
static int32_t g_blit_ready = 0;
static int32_t g_blit_bid = -1; /* the buffer behind g_blit_grid, -1 when none */
/* The BLIT_ATTACH intent while its answer is outstanding, 0 when none. */
static int32_t g_blit_attach_req = 0;
/* The bound framebuffer refused the grid (FBTEXT_IPC_ERROR to BLIT_ATTACH): no
 * attach is tried again until the next bind, and the text plane stays blank. */
static uint8_t g_blit_refused = 0;
/* The framebuffer's GEOMETRY_REQ intent while it is in flight, 0 when none:
 * the grid is attached once the geometry is known (vt_on_geometry). */
static int32_t g_geometry_req = 0;
/* A repaint of the visible text slot could not be sent (no grid attached, or
 * the driver's queue stayed full); vt_render_active repaints again at the
 * loop's next wake. */
static uint8_t g_repaint_owed = 0;
_Static_assert(VT_FIXED_SLOTS == VT_CONSOLE_FIXED_SLOTS,
               "the kernel's pin check counts the same fixed slots as the vt");
_Static_assert(VT_SLOT_CELLS <= VT_BLIT_MAX_CELLS,
               "the blit grid holds any slot's grid, so a repaint copies it whole");

/* The vt's own notification endpoint for its pseudo slots' streams, granted to
 * every master that attaches one (VT_PTY_STREAM_REQ): a master rings it once
 * it has drained a ring whose space wait the vt armed, and the loop answers
 * by flushing every pseudo slot's backlog (vt_slots_pty_space). -1 when it
 * could not be created, in which case VT_PTY_STREAM_REQ is refused. */
static int32_t g_pty_bell = -1;

/* Emit a 32-bit debug_mark tag encoding event (8 bits) and two 12-bit values.
 * Compiled out when WASMOS_TRACE == 0. */
static void vt_trace_mark(uint8_t event, uint16_t a, uint16_t b) {
#if WASMOS_TRACE
    uint32_t tag =
        ((uint32_t)event << 24) | (((uint32_t)(a & 0x0FFFu)) << 12) | (uint32_t)(b & 0x0FFFu);
    (void)wasmos_debug_mark((int32_t)tag);
#else
    (void)event;
    (void)a;
    (void)b;
#endif
}

/* The tty of slot `number`, or NULL when no such slot exists. */
static vt_tty_t* vt_tty_of(uint32_t number) {
    vt_slot_t* slot = vt_slots_get(&g_slots, number);
    return slot ? &slot->tty : 0;
}

/* The endpoint that claimed vt-0's reader role: the compositor, which takes
 * decoded keys and visibility changes for the GUI slot; -1 until it has. */
static int32_t vt_gfx_sink(void) {
    vt_slot_t* slot = vt_slots_get(&g_slots, 0);
    return slot ? slot->reader_ep : -1;
}

/* Wake a slot's registered reader so it drains the input queue (push model),
 * instead of the reader polling VT_IPC_READ_REQ. */
static void vt_notify_reader(uint32_t tty_index) {
    vt_slot_t* slot = vt_slots_get(&g_slots, tty_index);
    if (!slot) {
        return;
    }
    int32_t reader = slot->reader_ep;
    if (reader >= 0) {
        (void)wasmos_ipc_send(reader, g_vt_ep, VT_IPC_INPUT_NOTIFY, 0, (int32_t)tty_index, 0, 0, 0);
    }
}

/* The pid of the process that owns `endpoint`, or 0 when it is not a live
 * endpoint: ipc_endpoint_next from the id below it names that endpoint if it
 * lives (abi/hostcalls.yaml). */
static uint32_t vt_pid_of_endpoint(void* user, int32_t endpoint) {
    wasmos_ipc_endpoint_info_t info;
    (void)user;
    if (endpoint <= 0 || wasmos_ipc_endpoint_next(endpoint - 1, 0, &info) != 0 ||
        info.id != (uint32_t)endpoint) {
        return 0u;
    }
    return info.owner_pid;
}

/* sysfs's add, as vt_sysfs.c queues its nodes. */
static int32_t vt_sysfs_queue(void* user, uint64_t parent_token, uint64_t token, uint8_t kind,
                              const char* name) {
    return wasmos_sys_sysfs_owner_add(
        (wasmos_sys_sysfs_owner_t*)user, parent_token, token, kind, name, 0);
}

/* A pseudo slot opened: register its directory. While no sysfs is known the
 * helper drops it, and the next replay registers it from the table. */
static void vt_sysfs_publish_slot(const vt_slot_t* slot) {
    if (g_sysfs_ep >= 0) {
        (void)vt_sysfs_add_slot(slot, vt_sysfs_queue, &g_sysfs_owner);
        wasmos_sys_sysfs_owner_flush(&g_sysfs_owner);
    }
}

/* A pseudo slot closed: remove its directory and everything in it. */
static void vt_sysfs_retire_slot(uint32_t number) {
    if (g_sysfs_ep >= 0) {
        (void)wasmos_sys_sysfs_owner_unregister(&g_sysfs_owner,
                                                vt_sysfs_slot_token(number, VT_SYSFS_SLOT_DIR));
        wasmos_sys_sysfs_owner_flush(&g_sysfs_owner);
    }
}

/* Hang up a shell whose pseudo slot was closed (vt_slots_close_pseudo): one
 * last VT_IPC_INPUT_NOTIFY makes it read, and the read of a slot that no
 * longer exists fails with WASMOS_ERR_VT_BAD_TTY_ID, on which it exits. Slot
 * numbers are never reused, so the read cannot reach a later slot. */
static void vt_hangup_shell(int32_t endpoint, uint32_t number, void* user) {
    (void)user;
    (void)wasmos_ipc_send(endpoint, g_vt_ep, VT_IPC_INPUT_NOTIFY, 0, (int32_t)number, 0, 0, 0);
}

/* A pseudo slot closed: the kernel forgets its owner, so no spawn can be
 * pinned to it any more (console_pty_owner_set). */
static void vt_pty_forget(uint32_t number, void* user) {
    (void)user;
    (void)wasmos_console_pty_owner_set((int32_t)number, 0);
    /* A /dev/tty descriptor on the slot reads end of file from now on. */
    vt_ttydev_hangup_slot(&g_ttydevs, number);
    vt_sysfs_retire_slot(number);
}

/* What every close of a pseudo slot does beyond freeing it. */
static const vt_slot_close_ops_t g_pty_close = {vt_pty_forget, vt_hangup_shell, 0};

/* The context that owns `endpoint`, or 0 (never a guest's) when it has none.
 * The kernel has verified that a request's source endpoint belongs to its
 * sender (doc 09), so this names the process a request came from. */
static uint32_t vt_context_of(int32_t endpoint) {
    int32_t context = wasmos_ipc_endpoint_owner(endpoint);
    return context > 0 ? (uint32_t)context : 0u;
}

/* The controlling slot of the process that owns `endpoint`, when the kernel
 * can say (console_ctty_of); asked only where vt_slot_needs_peer says so. */
static vt_peer_t vt_peer_of(int32_t endpoint) {
    vt_peer_t peer = {0u, 0u};
    uint32_t context = vt_context_of(endpoint);
    uint32_t ctty = 0;
    if (context != 0u && wasmos_console_ctty_of((int32_t)context, &ctty) == 0) {
        peer.known = 1u;
        peer.ctty = ctty;
    }
    return peer;
}

/* A framebuffer request whose loss costs nothing lasting (a cursor move): a
 * full driver queue is retried for up to VT_FB_SEND_RETRIES yields. Returns 0,
 * the send's error, or WASMOS_NOENT when no framebuffer is bound. */
static int vt_fb_send(uint32_t type, int32_t arg0, int32_t arg1, int32_t arg2, int32_t arg3) {
    if (g_fb_ep < 0 || g_vt_ep < 0) {
        return WASMOS_NOENT;
    }
    uint32_t tries = 0;
    for (;;) {
        int32_t rc = wasmos_ipc_send(g_fb_ep, g_vt_ep, (int32_t)type, 0, arg0, arg1, arg2, arg3);
        if (rc == 0) {
            return 0;
        }
        if (rc != IPC_ERR_FULL) {
            return rc;
        }
        /* TODO(#1062): a full queue (IPC_ERR_FULL) has no event for room, so
         * the vt spends up to VT_FB_SEND_RETRIES yields on one update and then
         * drops it, where a send that waited for room would neither spin nor
         * lose the update. */
        if (++tries >= VT_FB_SEND_RETRIES) {
            return IPC_ERR_FULL;
        }
        (void)wasmos_sched_yield();
    }
}

/* A framebuffer request the screen depends on (a clear, a grid blit, the
 * overlay lock, the blit attach): a full driver queue is retried for up to
 * VT_FB_SWITCH_CTRL_RETRIES yields.  Returns 0, the send's error, or
 * WASMOS_NOENT when no framebuffer is bound. */
static int vt_fb_send_switch(uint32_t type, int32_t arg0, int32_t arg1, int32_t arg2,
                             int32_t arg3) {
    if (g_fb_ep < 0 || g_vt_ep < 0) {
        return WASMOS_NOENT;
    }
    uint32_t tries = 0;
    for (;;) {
        int32_t rc = wasmos_ipc_send(g_fb_ep, g_vt_ep, (int32_t)type, 0, arg0, arg1, arg2, arg3);
        if (rc == 0) {
            return 0;
        }
        /* TODO(#1062): a full queue (IPC_ERR_FULL) has no event for room, so
         * the vt yields up to VT_FB_SWITCH_CTRL_RETRIES times on one request. */
        if (rc != IPC_ERR_FULL || ++tries >= VT_FB_SWITCH_CTRL_RETRIES) {
            return rc;
        }
        (void)wasmos_sched_yield();
    }
}

static int vt_ipc_reply_retry(int32_t reply_endpoint, int32_t type, int32_t request_id,
                              int32_t arg0, int32_t arg1) {
    if (reply_endpoint < 0 || g_vt_ep < 0 || request_id == 0) {
        return -1;
    }
    uint32_t tries = 0;
    for (;;) {
        int32_t rc = wasmos_ipc_reply(reply_endpoint, g_vt_ep, type, request_id, arg0, arg1);
        if (rc == 0) {
            return 0;
        }
        if (rc != IPC_ERR_FULL) {
            return rc;
        }
        /* TODO(#1062): a full client queue (IPC_ERR_FULL) has no event for
         * room, so the vt spends up to VT_IPC_REPLY_RETRIES yields on one
         * reply and then drops it, and the client waits for an answer that
         * never comes. */
        if (++tries >= VT_IPC_REPLY_RETRIES) {
            return IPC_ERR_FULL;
        }
        (void)wasmos_sched_yield();
    }
}

/* Take the framebuffer's new text geometry: every slot the vt renders there is
 * re-laid out in place, and a pseudo slot keeps the geometry its master gave
 * it (vt_slots_follow_framebuffer). */
static void vt_regrid(uint16_t cols, uint16_t rows) {
    if (vt_slots_follow_framebuffer(&g_slots, cols, rows) == WASMOS_OK) {
        g_vt_cols = cols;
        g_vt_rows = rows;
    }
}

static void vt_fb_set_cursor(const vt_tty_t* tty) {
    if (!tty || !tty->cursor_visible) {
        return;
    }
    (void)vt_fb_send(
        FBTEXT_IPC_CURSOR_SET_REQ, (int32_t)tty->cursor_col, (int32_t)tty->cursor_row, 0, 0);
}

static void vt_serial_flush(void) {
    if (g_serial_out_len == 0) {
        return;
    }
    (void)wasmos_serial_owner_write(addr_cast(int32_t, g_serial_out), (int32_t)g_serial_out_len);
    g_serial_out_len = 0;
}

/* Output on its way into a slot's terminal (wasmos/libterm.h): bytes are
 * collected and fed in runs, since each feed is a call into libterm.wlp.
 * Every writer of a run flushes it before it returns (vt_slot_write, the
 * console-ring drain), so a run never outlives the message that produced it
 * and never names a slot that has since been freed. */
static vt_slot_t* g_feed_slot = 0;
static uint8_t g_feed[256];
static uint32_t g_feed_len = 0;

static void vt_feed_flush(void) {
    if (g_feed_len != 0u && g_feed_slot && g_feed_slot->tty.term) {
        wasmos_term_input(g_feed_slot->tty.term, g_feed, g_feed_len);
    }
    g_feed_len = 0;
}

/* Queue one output byte for `slot`'s terminal. A line feed is fed as CR LF
 * (ONLCR, the Unix tty output default): a program's "\n" ends its line and
 * returns the carriage, whereas the terminal's own line feed only moves down.
 * Translated here rather than by putting the terminal in line-feed/new-line
 * mode, which a program can switch off and which also changes what Enter
 * sends. */
static void vt_feed_byte(vt_slot_t* slot, uint8_t byte) {
    if (slot != g_feed_slot) {
        vt_feed_flush();
        g_feed_slot = slot;
    }
    if (g_feed_len + 2u > (uint32_t)sizeof(g_feed)) {
        vt_feed_flush();
    }
    if (byte == '\n') {
        g_feed[g_feed_len++] = '\r';
    }
    g_feed[g_feed_len++] = byte;
}

/* Sink of a slot's merged output stream (vt_outmux.h): every byte goes to the
 * slot's terminal, which marks the slot for the next draw, and the
 * serial-bound slot's bytes are also queued for serial as they are. Serial is
 * mirrored only once the console ring is registered, because until then the
 * kernel still transmits console output itself. */
static void vt_slot_sink(void* user, uint8_t byte) {
    vt_slot_t* slot = (vt_slot_t*)user;
    vt_feed_byte(slot, byte);
    slot->dirty = 1;
    if (slot->number == g_serial_tty && g_klog_ring_ready) {
        g_serial_out[g_serial_out_len++] = byte;
        if (g_serial_out_len == (uint32_t)sizeof(g_serial_out)) {
            vt_serial_flush();
        }
    }
}

/* Writer output for a slot: a console write of a process on that slot, or the
 * VT's own echo of typed input. Every byte is reported to the slot's line
 * discipline (vt_ldisc_output), which keeps the column its next line starts
 * at. A pseudo slot's goes to its master's stream as it is
 * (vt_slots_pty_output); a text slot's through its merge into its terminal. */
static void vt_slot_write(uint32_t number, const uint8_t* bytes, uint32_t len) {
    vt_slot_t* slot = number == 0 ? 0 : vt_slots_get(&g_slots, number);
    if (!slot) {
        return;
    }
    vt_ldisc_output(&slot->tty, bytes, len);
    if (slot->kind == VT_SLOT_PSEUDO) {
        vt_slots_pty_output(&g_slots, slot, bytes, len);
        return;
    }
    vt_outmux_set_cols(&slot->outmux, slot->tty.cols);
    vt_outmux_write(&slot->outmux, bytes, len, vt_slot_sink, slot);
    vt_feed_flush();
}

static void vt_blit_init(void);

/* Repaint tty_index onto the framebuffer, drawing its terminal first when
 * output reached it since its last draw (vt_slot_sync).  The terminal reports
 * no scroll or damage events, so a repaint is always the whole grid: copied
 * into the blit buffer and sent as one FBTEXT_IPC_BLIT_GRID_REQ
 * (vt_fb_send_switch).  A grid whose attach failed locally is attached again
 * here, but never while the geometry query is in flight -- its answer attaches
 * (vt_on_geometry) -- and never after the framebuffer refused it.  A repaint
 * that cannot be sent -- no grid attached, or the driver's queue stayed full
 * through every retry -- sets g_repaint_owed, and vt_render_active repaints
 * again at the loop's next wake: a blit carries the whole grid, so a later one
 * replaces the lost one.  A slot switch is not failed for it.
 * TODO(#1220): nothing wakes the loop for that retry -- it parks untimed and
 * no event reports room on the driver's queue (#1062) -- so on an idle system
 * the slot stays blank until an unrelated message arrives.  Returns 0, or -1
 * for an invalid slot or an unallocated grid. */
static int32_t vt_replay_tty(uint32_t tty_index) {
    vt_slot_t* slot = vt_slots_get(&g_slots, tty_index);
    if (!slot || !slot->tty.cells) {
        return -1;
    }
    if (slot->dirty) {
        vt_slot_sync(slot);
    }
    vt_tty_t* tty = &slot->tty;
    g_repaint_owed = 0;
    if (g_fb_ep < 0) {
        return 0; /* the next framebuffer bind repaints (vt_on_geometry) */
    }
    if (!g_blit_ready && g_geometry_req == 0 && !g_blit_refused) {
        vt_blit_init();
    }
    if (!g_blit_ready || !g_blit_grid) {
        g_repaint_owed = 1;
        return 0;
    }
    uint32_t cells = (uint32_t)tty->rows * (uint32_t)tty->cols;
    memcpy(g_blit_grid, tty->cells, cells * (uint32_t)sizeof(fbtext_blit_cell_t));
    if (vt_fb_send_switch(FBTEXT_IPC_BLIT_GRID_REQ, (int32_t)tty->cols, (int32_t)tty->rows, 0, 0) !=
        0) {
        g_repaint_owed = 1;
        return 0;
    }
    vt_fb_set_cursor(tty);
    return 0;
}

/* Repaint the visible text slot when output has reached it since its last
 * draw, or when its last repaint could not be sent (g_repaint_owed). Runs once
 * a batch of output is in -- after a console-ring drain and after every
 * message the loop handles -- so a burst of output costs one repaint, not one
 * per byte. Never during a switch, whose replay repaints, and never for vt-0,
 * which the compositor draws. */
static void vt_render_active(void) {
    vt_slot_t* slot = vt_slots_get(&g_slots, g_active_tty);
    if (!slot || !(slot->dirty || g_repaint_owed) || g_active_tty == 0u || g_switch_barrier) {
        return;
    }
    (void)vt_replay_tty(g_active_tty);
}

static void vt_init_ttys(void) {
    g_active_tty = VT_KLOG_TTY;
    g_switch_generation = 1;
    g_switch_barrier = 0;
}

/* Tell the compositor (the vt-0 key sink) whether vt-0 is the visible slot, so
 * it owns the framebuffer only while visible. `generation` is the switch
 * generation the change belongs to; the compositor echoes it in the
 * VT_IPC_VIS_RELEASED that answers a hide. */
static void vt_notify_gfx_visibility(int32_t visible, uint32_t generation) {
    int32_t sink = vt_gfx_sink();
    if (sink < 0) {
        return; /* compositor has not claimed vt-0 yet */
    }
    (void)wasmos_ipc_send(
        sink, g_vt_ep, VT_IPC_VIS_NOTIFY, 0, visible ? 1 : 0, (int32_t)generation, 0, 0);
}

/* FIXME: rapid Ctrl+Shift+Fn switching can intermittently render duplicated or
 * misaligned prompts (framebuffer only; the cell grid is correct).  No reliable
 * repro sequence exists yet, which is why the VT trace markers (switch and
 * writer-registration events) stay enabled. */
static int32_t vt_switch_tty(uint32_t tty_index) {
    vt_slot_t* target = vt_slots_get(&g_slots, tty_index);
    if (!target) {
        return WASMOS_ERR_VT_BAD_TTY_ID;
    }
    int32_t allowed = vt_slot_may_show(target);
    if (allowed != WASMOS_OK) {
        return allowed;
    }
    if (tty_index == g_active_tty) {
        return 0;
    }

    uint32_t prev_active = g_active_tty;
    g_switch_barrier = 1;

    /* Allow logical tty switching even when framebuffer control is unavailable
     * (startup races/headless mode). This keeps VT/CLI state consistent and
     * avoids reporting spurious switch failures to user-space. */
    if (g_fb_ep < 0) {
        g_switch_generation++;
        g_active_tty = tty_index;
        vt_trace_mark(VT_TRACE_SWITCH,
                      (uint16_t)(tty_index & 0x0FFFu),
                      (uint16_t)(g_switch_generation & 0x0FFFu));
        g_switch_barrier = 0;
        return 0;
    }

    /* Leaving vt-0 for a text slot: the gfx overlay is locked (the compositor
     * owned the framebuffer), so unlock it BEFORE the clear/replay below: the
     * framebuffer driver draws nothing while the overlay is locked, so a
     * repaint sent before the unlock would be lost. */
    if (prev_active == 0 && tty_index != 0) {
        /* Tell the compositor to stop drawing before the text slot is
         * repainted. The notify is queued behind whatever the compositor is
         * composing, so a frame it composes before reaching it can still land
         * over the repaint below; its VT_IPC_VIS_RELEASED answer, tagged with
         * the generation this switch produces, repaints the slot again. */
        vt_notify_gfx_visibility(0, g_switch_generation + 1u);
        (void)vt_fb_send_switch(FBTEXT_IPC_GFX_OVERLAY_REQ, 0, 0, 0, 0);
    }

    if (vt_fb_send_switch(FBTEXT_IPC_CLEAR_REQ, 0, 0, 0, 0) != 0) {
        g_switch_barrier = 0;
        return WASMOS_ERR_VT_SWITCH_CLEAR;
    }
    if (vt_replay_tty(tty_index) != 0) {
        g_switch_barrier = 0;
        return WASMOS_ERR_VT_SWITCH_REPLAY;
    }
    g_switch_generation++;
    g_active_tty = tty_index;
    vt_trace_mark(VT_TRACE_SWITCH,
                  (uint16_t)(tty_index & 0x0FFFu),
                  (uint16_t)(g_switch_generation & 0x0FFFu));
    g_switch_barrier = 0;
    if (tty_index == 0) {
        /* Compositor is taking the framebuffer: lock the overlay so the fb
         * driver stops draining the console ring onto the gfx surface. */
        (void)vt_fb_send_switch(FBTEXT_IPC_GFX_OVERLAY_REQ, 1, 0, 0, 0);
        /* vt-0 is visible again: the compositor owns the framebuffer, so let it
         * repaint.  The overlay is already locked above, so its render lands on
         * a surface the framebuffer driver will not draw text over. */
        vt_notify_gfx_visibility(1, g_switch_generation);
    }
    /* (The vt-0 -> text "hidden" notify and overlay unlock happen before the
     * replay above; the compositor's VT_IPC_VIS_RELEASED repaints once more.) */
    return 0;
}

/* The active keyboard layout (vt_keymap.h), the system's only decoder: the
 * built-in US layout until vt_keymap_load applies a file from
 * /wasmos/system/keymaps (vt_parse_keymap); on any failure the layout in use
 * stays. */
static vt_keymap_t g_km;

/* vt_keymap_load's apply hook: a layout file replaces the active layout
 * whole (vt_keymap_replace) once it has a row -- a key the file has no row
 * for types nothing -- and a file without rows changes nothing. The modifiers
 * and held keys (g_keys) are not the layout's, so a replacement keeps them. */
static int vt_parse_keymap(const char* data, uint32_t len) {
    static vt_keymap_t parsed;
    return vt_keymap_replace(&g_km, &parsed, data, len);
}

/* The build's default layout (Kconfig "Default keyboard layout",
 * src/services/vt/BUILD.py), loaded when the boot configuration names none
 * that can be read. */
#ifndef VT_KEYMAP_DEFAULT
#define VT_KEYMAP_DEFAULT "us"
#endif

/* The boot selection and switches (vt_keymap_load.h). */
static vt_keymap_load_t g_keymap;

/* The VT_IPC_SET_KEYMAP_REQ being served: answered when its read ends
 * (vt_keymap_switched). vt_keymap_load reads one layout at a time, so there is
 * at most one. */
static int32_t g_keymap_reply_ep = -1;
static int32_t g_keymap_request_id = 0;

/* vt_keymap_load's switch hook: answer the VT_IPC_SET_KEYMAP_REQ being
 * served, RESP arg0=the rows applied or ERROR arg0=the code. */
static void vt_keymap_switched(void* user, int32_t status, int rows) {
    (void)user;
    if (g_keymap_request_id == 0) {
        return;
    }
    (void)vt_ipc_reply_retry(g_keymap_reply_ep,
                             status == 0 ? VT_IPC_RESP : VT_IPC_ERROR,
                             g_keymap_request_id,
                             status == 0 ? rows : status,
                             0);
    g_keymap_reply_ep = -1;
    g_keymap_request_id = 0;
}

/* Serve VT_IPC_SET_KEYMAP_REQ (abi/opcodes.yaml; wasmos/keymap.h): the sender
 * needs keymap.set, and the descriptor must be in a buffer the sender lent the
 * vt READ (xfer_buffer_lent_by, doc 12). Returns 0 when the read is under way
 * and vt_keymap_switched answers, else the code to answer now. */
/* vt_keymap_request_take's read hook: the request's buffer, only when its
 * sender (`user`, the source endpoint) lent it READ. */
static int32_t vt_keymap_request_read(void* user, int32_t buffer, void* dst, uint32_t len,
                                      uint32_t offset) {
    const int32_t source = (int32_t)(intptr_t)user;
    const uint32_t context = vt_context_of(source);
    if (context == 0u) {
        return WASMOS_ERR_VT_KEYMAP_BAD_REQUEST;
    }
    const int32_t rc =
        wasmos_xfer_buffer_lent_by(buffer, (int32_t)context, WASMOS_BUFFER_GRANT_READ);
    if (rc != 0) {
        return rc;
    }
    return wasmos_xfer_buffer_read(buffer, dst, (int32_t)len, (int32_t)offset);
}

static int32_t vt_keymap_set(const wasmos_ipc_message_t* msg) {
    char name[VT_KEYMAP_NAME_MAX + 1u];
    const int32_t len =
        vt_keymap_request_take(wasmos_ipc_endpoint_has_cap(msg->source, WASMOS_CAP_KEYMAP_SET) == 1,
                               msg->arg0,
                               msg->arg1,
                               msg->arg2,
                               vt_keymap_request_read,
                               (void*)(intptr_t)msg->source,
                               name,
                               (uint32_t)sizeof(name));
    if (len < 0) {
        return len;
    }
    return vt_keymap_load_switch(&g_keymap, g_fs_ep, name, (uint32_t)len);
}

/* Echo a typed byte into its slot (VT_INPUT_MODE_ECHO).  It is writer output of
 * that slot like any other, so it lands in the slot's grid whether or not the
 * slot is visible, and on serial when the slot is serial-bound. */
static void vt_ldisc_echo_to_slot(void* user, vt_tty_t* tty, uint8_t ch) {
    (void)user;
    vt_slot_write(tty->slot, &ch, 1u);
}

static void vt_ldisc_wake_reader(void* user, vt_tty_t* tty) {
    (void)user;
    vt_notify_reader(tty->slot);
}

/* Input is duplicated: every committed byte also goes to each /dev/tty
 * descriptor bound to the slot (vt_ttydev.h). Waiting READs are answered after
 * the message that committed it, so a line reaches a reader whole. */
static void vt_ldisc_committed(void* user, vt_tty_t* tty, uint8_t ch) {
    (void)user;
    vt_ttydev_commit(&g_ttydevs, tty->slot, ch);
}

/* The one line discipline every slot's input goes through (vt_ldisc.h). */
static const vt_ldisc_t g_ldisc = {
    vt_ldisc_echo_to_slot, vt_ldisc_wake_reader, vt_ldisc_committed, 0};

/* What a slot's terminal sends its program (vt_slots_t.reply): an encoded key
 * (wasmos_term_key) or the answer to a query the program wrote (device
 * attributes, cursor position). It enters the slot's input queue as typed
 * bytes do, past line editing and echo, as a terminal's answer reaches a
 * program through a pty. `user` is the slot's number. */
static void vt_term_reply(void* user, const uint8_t* bytes, uint32_t len) {
    vt_tty_t* tty = vt_tty_of((uint32_t)(uintptr_t)user);
    if (!tty) {
        return;
    }
    for (uint32_t i = 0; i < len; ++i) {
        (void)vt_ldisc_push(&g_ldisc, tty, bytes[i]);
    }
}

static void vt_input_handle_char(uint32_t tty_index, uint8_t ch) {
    vt_ldisc_input(&g_ldisc, vt_tty_of(tty_index), ch);
}

/* Type a character into a slot: its UTF-8 bytes, which is what a program on
 * the slot reads. */
static void vt_input_handle_code_point(uint32_t tty_index, uint32_t cp) {
    uint8_t utf8[4];
    uint32_t n = termline_utf8_encode(cp, utf8);
    for (uint32_t i = 0; i < n; ++i) {
        vt_input_handle_char(tty_index, utf8[i]);
    }
}

/* Forward a decoded key event to the compositor (the vt-0 key sink), which maps
 * it to a GFX_EVENT_KEY for the focused window.  The vt is the single decoder,
 * so the message carries the decoded character plus the raw scancode and
 * modifier state.
 * arg0=`cp`, the Unicode code point the key types, decoded without regard to
 * Ctrl (0 if none) -- a release carries its press's (vt_keys.h) -- arg1=scancode,
 * arg2=flags (bit0=down, bit1=extended, bit2=shift, bit3=ctrl, bit4=altgr). */
static void vt_forward_key_to_compositor(int32_t scancode, int32_t keyup, int32_t extended,
                                         uint32_t cp) {
    int32_t sink = vt_gfx_sink();
    if (sink < 0) {
        return; /* compositor has not claimed vt-0 yet */
    }
    int32_t flags = (keyup == 0 ? 1 : 0) | (extended ? 2 : 0) | (g_keys.shift ? 4 : 0) |
                    (g_keys.ctrl ? 8 : 0) | (g_keys.altgr ? 16 : 0);
    (void)wasmos_ipc_send(sink, g_vt_ep, VT_IPC_KEY_FORWARD, 0, (int32_t)cp, scancode, flags, 0);
}

/* The extended set-1 keys of the navigation and edit cluster and the keys
 * wasmos_term_key encodes them as. */
static const struct {
    uint8_t scancode;
    uint32_t key;
} g_vt_nav_keys[] = {
    {0x48, WASMOS_TERM_KEY_UP},
    {0x50, WASMOS_TERM_KEY_DOWN},
    {0x4D, WASMOS_TERM_KEY_RIGHT},
    {0x4B, WASMOS_TERM_KEY_LEFT},
    {0x47, WASMOS_TERM_KEY_HOME},
    {0x4F, WASMOS_TERM_KEY_END},
    {0x49, WASMOS_TERM_KEY_PAGE_UP},
    {0x51, WASMOS_TERM_KEY_PAGE_DOWN},
    {0x52, WASMOS_TERM_KEY_INSERT},
    {0x53, WASMOS_TERM_KEY_DELETE},
};

static void vt_handle_key_notify(int32_t scancode, int32_t keyup, int32_t extended) {
    /* Modifiers update the vt's own state and produce no text. On vt-0 they are
     * still forwarded, press and release, so a gfx app can bind a modifier as a
     * key of its own (a game's fire or run key); the flags word of every other
     * key carries the same state for apps that only need chords. */
    const vt_key_t key = vt_keys_event(&g_keys, &g_km, scancode, keyup, extended);
    if (key.modifier) {
        if (g_active_tty == 0) {
            vt_forward_key_to_compositor(scancode, keyup, extended, 0u);
        }
        return;
    }

    /* vt-0 is the compositor's slot: forward every event (press and release) to
     * it after the vt-owned switch hotkeys.  This is the sole keyboard path for
     * gfx apps; the compositor does not subscribe to the keyboard driver. */
    if (g_active_tty == 0) {
        if (keyup == 0) {
            if (scancode >= 0x3C && scancode <= 0x3E) { /* F2..F4 => tty1..tty3 */
                (void)vt_switch_tty((uint32_t)(scancode - 0x3B));
                return;
            }
            if (g_keys.ctrl && g_keys.shift && scancode >= 0x3B &&
                scancode <= 0x3E) { /* Ctrl+Shift+F1..F4 => tty0..tty3 */
                (void)vt_switch_tty((uint32_t)(scancode - 0x3B));
                return;
            }
        }
        vt_forward_key_to_compositor(scancode, keyup, extended, key.cp);
        return;
    }

    /* Text slots: only key-down produces input. */
    if (keyup != 0) {
        return;
    }

    vt_tty_t* active = vt_tty_of(g_active_tty);
    if (extended && g_active_tty != 0 && active) {
        vt_tty_t* tty = active;
        /* Extended set-1 keys include arrows plus nav/edit cluster. */
        if (tty->input_canonical) {
            if (scancode == 0x48) {
                vt_input_handle_char(g_active_tty, 0x10); /* Ctrl+P semantic */
                return;
            }
            if (scancode == 0x50) {
                vt_input_handle_char(g_active_tty, 0x0E); /* Ctrl+N semantic */
                return;
            }
            if (scancode != 0x1C && scancode != 0x35) {
                return;
            }
        }

        /* Raw mode: the terminal encodes the key as its modes ask (DECCKM
         * cursor keys, wasmos_term_key) and the bytes enter the queue through
         * vt_term_reply. */
        for (uint32_t i = 0; i < sizeof(g_vt_nav_keys) / sizeof(g_vt_nav_keys[0]); ++i) {
            if (g_vt_nav_keys[i].scancode == (uint8_t)scancode) {
                uint32_t mods = (g_keys.shift ? WASMOS_TERM_MOD_SHIFT : 0u) |
                                (g_keys.ctrl ? WASMOS_TERM_MOD_CTRL : 0u);
                vt_slot_t* slot = vt_slots_get(&g_slots, g_active_tty);
                if (slot) {
                    vt_slot_key(slot, g_vt_nav_keys[i].key, mods);
                }
                return;
            }
        }
    }

    if (g_keys.ctrl && g_keys.shift) {
        /* Set 1 scancodes: F1..F4 => 0x3B..0x3E map to tty0..tty3. */
        if (scancode >= 0x3B && scancode <= 0x3E) {
            (void)vt_switch_tty((uint32_t)(scancode - 0x3B));
            return;
        }
    }

    if (scancode <= 0) {
        return;
    }
    /* Ctrl+letter types its control character (Ctrl+C 0x03, Ctrl+U 0x15,
     * Ctrl+W 0x17, ...); any other key its code point, as UTF-8. Of the
     * extended keys only keypad Enter and keypad '/' type a character, the
     * same in every layout. */
    uint32_t cp = 0;
    if (extended) {
        cp = scancode == 0x1C ? (uint32_t)'\n' : scancode == 0x35 ? (uint32_t)'/' : 0u;
    } else {
        cp = g_keys.ctrl ? vt_keymap_control(&g_km, (uint32_t)scancode) : 0u;
        if (cp == 0) {
            cp = key.cp;
        }
    }
    if (cp == 0) {
        return;
    }
    /* tty0 is the system console mirror; CLI sessions are tty1+. */
    if (g_active_tty == 0) {
        return;
    }
    vt_input_handle_code_point(g_active_tty, cp);
}

/* Create the VT-owned console ring, map it into the VT's linear memory,
 * initialize the SPSC header, and hand its xfer-buffer id to the kernel, which
 * hands COM1 to the VT in the same step.  Best-effort: on any failure
 * g_klog_ring_ready stays 0, the kernel keeps transmitting all console output
 * itself, and the VT neither shows it nor mirrors any slot to serial. */
static void vt_klog_ring_init(void) {
    /* Overlay the SPSC ring on a BUFFER_KIND_TRANSFER xfer-buffer — the same
     * zero-copy transport the socket rings use (net.h), which handles WARP's
     * non-page-aligned linear-memory base for us.  The
     * VT's heap_pages/INITIAL_MEMORY (see linker.metadata) keep
     * WARP's scan ceiling under the 2 MiB low-guard so the overlay window lands
     * just above the VT's active memory, inside declared linear memory — a cheap
     * page-fault-in, not a multi-MiB commit that would stall the CLI handshake
     * or force the commit-probe to extend the module (which throws under WARP). */
    uint32_t region = wasmos_ringbuf_bytes_for(VT_KLOG_RING_CAPACITY);
    int32_t bid = wasmos_xfer_buffer_acquire((int32_t)region);
    if (bid <= 0) {
        return;
    }
    int32_t off = wasmos_xfer_buffer_map(bid);
    if (off < 0) {
        return;
    }
    void* base = ptr_cast(void, (uint32_t)off);
    if (wasmos_ringbuf_init(&g_klog_ring, base, region, VT_KLOG_RING_CAPACITY) != 0) {
        return;
    }
    /* Register g_vt_ep as the doorbell: the kernel pushes VT_IPC_KLOG_NOTIFY when
     * it has published bytes, which wakes the select below so an idle VT drains
     * klog instead of sitting on it until unrelated traffic arrives. */
    if (wasmos_klog_register_ring(bid, g_vt_ep) != 0) {
        return;
    }
    g_klog_ring_ready = 1;
}

/* Drain every pending console record: kernel log into VT_KLOG_TTY, a process's
 * console output into its controlling slot, both through that slot's merge
 * (vt_outmux.h).  Kernel log never targets vt-0, which shows no text; a record
 * naming a slot the table does not hold is dropped.
 *
 * The visible slot, if it received anything, is repainted once at the end
 * with one full-grid blit (vt_render_active).  The ring delivers bursts of
 * whole lines -- thousands of cells during boot -- and one framebuffer IPC per
 * batch, rather than per character, keeps them from flooding the driver's
 * queue.  The terminal is authoritative, so a batch repaint loses nothing. */
static void vt_drain_klog_ring(void) {
    if (!g_klog_ring_ready) {
        return;
    }
    /* Zeroed once per drain: every record read fills what it reports, and the
     * analyzer cannot see through the ring read to know that. */
    uint8_t record[VT_CONSOLE_RECORD_MAX] = {0};
    uint32_t consumed = 0;
    uint32_t consumed_bytes = 0;
    for (;;) {
        uint32_t len = 0;
        int32_t n =
            wasmos_ringbuf_read_record(&g_klog_ring, record, (uint32_t)sizeof(record), &len);
        if (n == WASMOS_ERR_LIBSYS_RING_RECORD_TOO_LARGE) {
            /* Longer than any record the kernel writes: skip it whole. */
            (void)wasmos_ringbuf_skip(&g_klog_ring, 4u + len);
            consumed++;
            continue;
        }
        if (n <= 0) {
            /* Empty ends the drain, and so does a corrupt ring, which no
             * further read repairs; a zero-length record was consumed and is
             * simply passed over. */
            if (n < 0) {
                break;
            }
            continue;
        }
        consumed++;
        if ((uint32_t)n < VT_CONSOLE_RECORD_SLOT_BYTES) {
            /* Shorter than any record the kernel writes: nothing to render. */
            continue;
        }
        consumed_bytes += (uint32_t)n;
        if (consumed_bytes >= VT_KLOG_CONSUMED_REPORT_BYTES) {
            /* A long drain reports as it goes: a writer parked on the full ring
             * resumes while the rest is rendered, instead of after all of it. */
            (void)wasmos_console_ring_consumed();
            consumed_bytes = 0;
        }
        uint32_t slot = vt_console_record_slot(record);
        const uint8_t* text = &record[VT_CONSOLE_RECORD_SLOT_BYTES];
        uint32_t text_len = (uint32_t)n - VT_CONSOLE_RECORD_SLOT_BYTES;
        vt_slot_t* target = slot == VT_CONSOLE_SLOT_KLOG ? 0 : vt_slots_get(&g_slots, slot);
        if (!target && slot != VT_CONSOLE_SLOT_KLOG) {
            /* A slot the table does not hold is a closed pseudo slot, written
             * to by a process its session left behind: dropped, since slot
             * numbers are never reused and nobody shows it any more. */
            continue;
        }
        if (!target) {
            /* Kernel log: vt-1 shows it. */
            vt_slot_t* klog = vt_slots_get(&g_slots, VT_KLOG_TTY);
            if (klog) {
                vt_outmux_set_cols(&klog->outmux, klog->tty.cols);
                vt_outmux_log(&klog->outmux, text, text_len, vt_slot_sink, klog);
                vt_feed_flush();
            }
        } else {
            vt_slot_write(slot, text, text_len);
        }
    }
    /* The read index has moved past every record taken above, so a writer the
     * kernel parked on a full ring (console_write) now finds room. Told before
     * the repaint, so the writer runs while this slot is redrawn. */
    if (consumed) {
        (void)wasmos_console_ring_consumed();
    }
    vt_render_active();
}

/* Drop the blit grid: forget an attach still awaiting its answer and release
 * the buffer, which revokes the framebuffer's borrow of it. */
static void vt_blit_release(void) {
    g_blit_ready = 0;
    g_blit_grid = 0;
    if (g_blit_attach_req > 0) {
        wasmos_sys_intent_cancel(&g_loop, g_blit_attach_req);
        g_blit_attach_req = 0;
    }
    if (g_blit_bid >= 0) {
        /* Releasing revokes the grant the previous framebuffer held. */
        (void)wasmos_xfer_buffer_release(g_blit_bid);
        g_blit_bid = -1;
    }
}

/* The framebuffer's answer to BLIT_ATTACH. A refusal leaves the text plane
 * blank: it is logged, the grid released, and no attach is tried again until
 * the next framebuffer bind (vt_on_fb_bound). */
static void vt_on_blit_attached(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    g_blit_attach_req = 0;
    if (msg->type == FBTEXT_IPC_RESP) {
        return;
    }
    printf("[vt] the framebuffer refused the blit grid (%d); text slots stay blank until it binds "
           "again\n",
           (int)msg->arg0);
    vt_blit_release();
    g_blit_refused = 1;
}

/* Set up the shared cell-grid blit buffer: acquire an xfer-buffer, map it into
 * the VT's linear memory (write side), grant the framebuffer driver READ
 * access, and hand it the buffer/borrow ids with BLIT_ATTACH, answered
 * through vt_on_blit_attached. The driver handles its queue in order, so a
 * BLIT_GRID sent before the answer finds the grid attached. Called once per
 * framebuffer bind, after the geometry query (vt_on_geometry). On a local
 * failure g_blit_ready stays 0, nothing reaches the screen, and the next
 * repaint (vt_replay_tty) attaches again. */
static void vt_blit_init(void) {
    vt_blit_release();
    if (g_fb_ep < 0) {
        return;
    }
    uint32_t bytes = VT_BLIT_MAX_CELLS * (uint32_t)sizeof(fbtext_blit_cell_t);
    g_blit_bid = wasmos_xfer_buffer_acquire((int32_t)bytes);
    if (g_blit_bid <= 0) {
        g_blit_bid = -1;
        return;
    }
    int32_t off = wasmos_xfer_buffer_map(g_blit_bid);
    int32_t grant =
        off < 0 ? -1 : wasmos_xfer_buffer_borrow(g_fb_ep, g_blit_bid, WASMOS_BUFFER_GRANT_READ);
    /* Hand the driver the ids to map; it renders on FBTEXT_IPC_BLIT_GRID_REQ. */
    if (grant < 0 || wasmos_sys_intent_send(&g_loop,
                                            g_fb_ep,
                                            g_vt_ep,
                                            FBTEXT_IPC_BLIT_ATTACH_REQ,
                                            g_blit_bid,
                                            grant,
                                            (int32_t)g_vt_cols,
                                            (int32_t)g_vt_rows,
                                            vt_on_blit_attached,
                                            0,
                                            &g_blit_attach_req) != 0) {
        g_blit_attach_req = 0;
        vt_blit_release();
        return;
    }
    g_blit_grid = ptr_cast(fbtext_blit_cell_t, (uint32_t)off);
    g_blit_ready = 1;
}

/* Path of the shell the vt spawns for a slot.  One CLI per slot, created the
 * first time that slot is put to use: a slot with no shell has nothing that
 * reads its input queue.
 *
 * The console slot's shell is NOT spawned here — sysinit starts it, last, after
 * the rest of the system is up.  The first prompt is what the test framework and
 * a human both read as "the machine is ready", and spawning it from the vt (which
 * comes up early) would put that prompt in the middle of boot and invite every
 * caller to start driving a half-started system. */
#define VT_CLI_PATH "/wasmos/system/services/cli.wap"

static int32_t g_proc_ep = -1;
/* Transfer buffer holding the path of an in-flight spawn request.  PM reads the
 * path out of it while handling the request, so it is released only once the
 * reply lands.  One spawn at a time: they are triggered by user-visible events
 * (a switch, a serial rebind) and never arrive in bursts. */
static int32_t g_spawn_path_bid = -1;

/* Release the path buffer once PM answers the spawn that named it; the reply is
 * matched to the request by the loop's intent, so no other PROC_IPC_RESP can
 * release a buffer PM may still be reading. */
static void vt_spawn_reply_done(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if (msg->type == PROC_IPC_ERROR) {
        printf("[vt] cli spawn failed: %d\n", (int)msg->arg1);
    }
    if (g_spawn_path_bid >= 0) {
        (void)wasmos_xfer_buffer_release(g_spawn_path_bid);
        g_spawn_path_bid = -1;
    }
}

/* Ask process-manager for a CLI pinned to `slot`.  Fire-and-forget with DETACH:
 * the vt must keep serving IPC while the child comes up, and a ready-gated spawn
 * would park the vt inside the request the new CLI needs answered.  The tty is
 * pinned rather than left to PM's round-robin, which would put the shell on some
 * other slot's queue where nothing reads it.  Best-effort: on any failure the
 * slot simply stays without a shell, and the next switch to it tries again. */
static void vt_spawn_cli_for_slot(uint32_t slot) {
    vt_slot_t* target = vt_slots_get(&g_slots, slot);
    if (!target || g_proc_ep < 0) {
        return;
    }
    if (!vt_slot_wants_lazy_cli(target)) {
        return; /* not a text slot, or it has a shell (sysinit's, or an earlier spawn) */
    }
    if (g_spawn_path_bid >= 0) {
        return; /* one in flight; the next switch to this slot retries */
    }
    static const char path[] = VT_CLI_PATH;
    uint32_t path_len = (uint32_t)sizeof(path) - 1u;
    int32_t bid = wasmos_xfer_buffer_acquire((int32_t)path_len + 1);
    if (bid <= 0) {
        return;
    }
    if (wasmos_xfer_buffer_write(bid, path, (int32_t)path_len, 0) != 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return;
    }
    /* Mark before sending: a failed send leaves the slot marked only until the
     * release below clears it, and a double spawn would give one slot two shells
     * competing for its input. */
    target->cli_spawned = 1;
    g_spawn_path_bid = bid;
    if (wasmos_sys_intent_send(&g_loop,
                               g_proc_ep,
                               g_vt_ep,
                               PROC_IPC_SPAWN_PATH,
                               (int32_t)(PROC_SPAWN_PATH_FLAG_DETACH | PROC_SPAWN_PATH_TTY(slot)),
                               (int32_t)(((uint32_t)bid << 12) | (path_len & 0xFFFu)),
                               0,
                               0,
                               vt_spawn_reply_done,
                               0,
                               0) != 0) {
        target->cli_spawned = 0;
        g_spawn_path_bid = -1;
        (void)wasmos_xfer_buffer_release(bid);
    }
}

/* ------------------------------------------------------------------ peers
 *
 * The four services the vt uses are followed by service-name watches, not looked
 * up once: each is used from the moment it registers, and again when a
 * restarted one registers anew, whatever order the system came up in. A peer's
 * WASMOS_IPC_HANGUP drops it (vt_on_peer_gone) until its watch reports the
 * next one. */

/* Repaint the visible text slot on a framebuffer that has just been attached or
 * re-laid out. vt-0 belongs to the compositor and is never repainted here. A
 * CLEAR that cannot be sent leaves the repaint owed (vt_render_active). */
static void vt_fb_repaint(void) {
    if (g_fb_ep < 0 || g_active_tty == 0u) {
        return;
    }
    if (vt_fb_send_switch(FBTEXT_IPC_CLEAR_REQ, 0, 0, 0, 0) == 0) {
        (void)vt_replay_tty(g_active_tty);
    } else {
        g_repaint_owed = 1;
    }
}

/* Re-lay the grids out for the framebuffer's text geometry, keeping the current
 * one for a dimension reported out of range. The blit grid is allocated at
 * VT_BLIT_MAX_CELLS, so it serves any geometry without being re-attached. */
static void vt_apply_geometry(int32_t cols, int32_t rows) {
    vt_regrid((cols >= 40 && cols <= (int32_t)VT_MAX_COLS) ? (uint16_t)cols : g_vt_cols,
              (rows >= 16 && rows <= (int32_t)VT_MAX_ROWS) ? (uint16_t)rows : g_vt_rows);
}

/* The framebuffer's geometry reply: re-lay the grids out for it (keeping the
 * current geometry when the query failed), attach the blit grid, repaint. */

static void vt_on_geometry(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    g_geometry_req = 0;
    if (msg->type == FBTEXT_IPC_RESP) {
        vt_apply_geometry(msg->arg0, msg->arg1);
    }
    vt_blit_init();
    vt_fb_repaint();
}

static void vt_on_fb_bound(void* user, wasmos_sys_svc_watch_t* watch, int32_t endpoint) {
    (void)user;
    (void)watch;
    vt_blit_release();
    g_blit_refused = 0;
    g_fb_ep = endpoint;
    if (wasmos_sys_intent_send(&g_loop,
                               g_fb_ep,
                               g_vt_ep,
                               FBTEXT_IPC_GEOMETRY_REQ,
                               0,
                               0,
                               0,
                               0,
                               vt_on_geometry,
                               0,
                               &g_geometry_req) != 0) {
        vt_blit_init();
        vt_fb_repaint();
    }
}

static void vt_on_kbd_bound(void* user, wasmos_sys_svc_watch_t* watch, int32_t endpoint) {
    (void)user;
    (void)watch;
    g_kbd_ep = endpoint;
    (void)wasmos_ipc_send(g_kbd_ep, g_vt_ep, KBD_IPC_SUBSCRIBE_REQ, 1, 0, 0, 0, 0);
}

/* COM1 RX arrives from the serial driver as VT_IPC_SERIAL_INPUT_REQ pushes into
 * the serial-bound slot once the vt has subscribed. */
static void vt_on_sin_bound(void* user, wasmos_sys_svc_watch_t* watch, int32_t endpoint) {
    (void)user;
    (void)watch;
    g_serial_in_ep = endpoint;
    (void)wasmos_ipc_send(g_serial_in_ep, g_vt_ep, SERIAL_IPC_SUBSCRIBE_REQ, 1, 0, 0, 0, 0);
}

static void vt_on_fs_bound(void* user, wasmos_sys_svc_watch_t* watch, int32_t endpoint) {
    (void)user;
    (void)watch;
    g_fs_ep = endpoint;
    vt_keymap_load_start(&g_keymap, g_fs_ep);
}

/* A watch ends on its own only when the process manager refuses a request; the
 * vt then runs without that peer, as it does before the peer registers. */
static void vt_on_watch_failed(void* user, wasmos_sys_svc_watch_t* watch, int32_t status) {
    (void)user;
    printf("[vt] watching %s failed: %d\n", watch->name, (int)status);
}

static void vt_start_watch(wasmos_sys_svc_watch_t* watch, const char* name,
                           wasmos_sys_svc_bind_fn on_bind) {
    int32_t rc =
        wasmos_sys_svc_watch_start(&g_watches, watch, name, 0, on_bind, vt_on_watch_failed, 0);
    if (rc != 0) {
        printf("[vt] cannot watch %s: %d\n", name, (int)rc);
    }
}

/* A peer's process ended. Forget its endpoint, so the vt stops addressing it and
 * the watch reports a restarted provider even when it gets the same endpoint
 * id. */
static void vt_on_peer_gone(int32_t endpoint) {
    if (endpoint < 0) {
        return;
    }
    if (endpoint == g_fb_ep) {
        g_fb_ep = -1;
        if (g_geometry_req > 0) {
            wasmos_sys_intent_cancel(&g_loop, g_geometry_req);
            g_geometry_req = 0;
        }
        vt_blit_release();
        wasmos_sys_svc_watch_forget(&g_watch_fb);
    }
    if (endpoint == g_kbd_ep) {
        g_kbd_ep = -1;
        wasmos_sys_svc_watch_forget(&g_watch_kbd);
    }
    if (endpoint == g_serial_in_ep) {
        g_serial_in_ep = -1;
        wasmos_sys_svc_watch_forget(&g_watch_sin);
    }
    if (endpoint == g_fs_ep) {
        g_fs_ep = -1;
        vt_keymap_load_abandon(&g_keymap);
        wasmos_sys_svc_watch_forget(&g_watch_fs);
    }
}

/* ---------------------------------------------------------- registration */

static int32_t g_register_bid = -1;

static void vt_on_registered(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if (g_register_bid >= 0) {
        (void)wasmos_xfer_buffer_release(g_register_bid);
        g_register_bid = -1;
    }
    if (msg->type != SVC_IPC_REGISTER_RESP) {
        printf("[vt] registering \"vt\" failed: %d/%d\n", (int)msg->arg0, (int)msg->arg1);
    }
}

/* With the boot option debug.vt_register_delay_ms=<ms>, wait that long before
 * registering "vt". After a restart the name is still bound to the killed vt's
 * endpoint until then, so a client that looks it up in the meantime sees the
 * stale binding (tests/test_vt_restart_shell_input.py). The wait blocks on a
 * select set whose one endpoint nothing sends to; that endpoint lives as long
 * as the vt, since endpoints are released only at exit. Absent or malformed:
 * no wait and no endpoint. */
static void vt_debug_delay_register(void) {
    static const char key[] = "debug.vt_register_delay_ms";
    char value[16];
    int32_t n = wasmos_env_get(key, (int32_t)(sizeof(key) - 1u), value, (int32_t)sizeof(value));
    uint32_t ms = 0;
    for (int32_t i = 0; i < n && value[i] >= '0' && value[i] <= '9'; i++) {
        ms = ms * 10u + (uint32_t)(value[i] - '0');
    }
    if (n <= 0 || ms == 0) {
        return;
    }
    int32_t ep = wasmos_ipc_create_endpoint();
    if (ep < 0) {
        return;
    }
    int32_t sel = wasmos_ipc_select_create();
    if (sel >= 0 && wasmos_ipc_select_add(sel, ep) == 0) {
        printf("[vt] debug: registration delayed %u ms\n", (unsigned)ms);
        (void)wasmos_ipc_select_wait_timeout(sel, (int32_t)ms);
    }
    if (sel >= 0) {
        (void)wasmos_ipc_select_destroy(sel);
    }
}

/* Register g_vt_ep as "vt". The descriptor travels in a buffer the vt owns,
 * released on the reply, which the loop matches by request id and sender (the
 * process manager) on the service endpoint itself. */
static int vt_register(int32_t proc_endpoint) {
    svc_register_desc_t desc;
    memset(&desc, 0, sizeof(desc));
    desc.version = WASMOS_SVC_REGISTER_DESC_VERSION;
    desc.service_endpoint = (uint32_t)g_vt_ep;
    memcpy(desc.name, "vt", 3);
    g_register_bid = wasmos_xfer_stage(&desc, (int32_t)sizeof(desc));
    if (g_register_bid < 0) {
        g_register_bid = -1;
        return -1;
    }
    if (wasmos_sys_intent_send(&g_loop,
                               proc_endpoint,
                               g_vt_ep,
                               SVC_IPC_REGISTER_DESC_REQ,
                               0,
                               (int32_t)sizeof(desc),
                               g_register_bid,
                               0,
                               vt_on_registered,
                               0,
                               0) != 0) {
        (void)wasmos_xfer_buffer_release(g_register_bid);
        g_register_bid = -1;
        return -1;
    }
    return 0;
}

/* Consumes the process manager's acknowledgement of NOTIFY_READY. */
static void vt_on_ready_ack(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    (void)msg;
}

/* ------------------------------------------------- /dev/tty and /sys/tty */

/* The leaves of tty/, rendered from the slot table as they are read
 * (vt_sysfs.h); devices/char/tty is a STREAM and renders nothing. */
static int32_t vt_tty_on_render(void* user, uint64_t token, char* out, uint32_t cap) {
    vt_sysfs_view_t view = {&g_slots,
                            g_active_tty,
                            g_serial_tty,
                            vt_keymap_load_active(&g_keymap),
                            vt_pid_of_endpoint,
                            0};
    (void)user;
    return vt_sysfs_render(&view, token, out, cap);
}

/* A sysfs appeared (or asked for the tree again): register /dev/tty and the
 * slot table as it stands. A descriptor a sysfs other than this one opened
 * went with that sysfs. */
static void vt_tty_on_replay(void* user, wasmos_sys_sysfs_owner_t* owner) {
    (void)user;
    (void)vt_ttydev_forget_others(&g_ttydevs, owner->sysfs_endpoint);
    if (wasmos_sys_sysfs_owner_add(
            owner, 0, VT_SYSFS_TOKEN_DEV_TTY, SYSFS_NODE_STREAM, "devices/char/tty", 0) != 0) {
        printf("[vt] cannot queue /sys/devices/char/tty\n");
    }
    vt_sysfs_add_tree(&g_slots, vt_sysfs_queue, owner);
}

static void vt_tty_on_refused(void* user, int32_t status, int32_t index) {
    (void)user;
    printf("[vt] sysfs did not apply a request: %d at entry %d\n", (int)status, (int)index);
}

/* Answer a request; returns whether the answer was sent. */
static int vt_tty_answer(const wasmos_sys_sysfs_stream_t* req, int32_t code, uint32_t len) {
    return wasmos_sys_sysfs_stream_answer(&g_sysfs_owner, req, code, len) == 0;
}

/* Hold a READ on `dev` until it can be answered. */
static void vt_tty_hold_read(vt_ttydev_t* dev, const wasmos_sys_sysfs_stream_t* req) {
    dev->waiting = 1;
    dev->wait.request_id = req->request_id;
    dev->wait.data_buffer = req->data_buffer;
    dev->wait.len = req->len;
}

/* Answer a READ on `dev` with what its queue holds, up to the READ's length,
 * or with end of file after a hangup; a reader's buffer that cannot be written
 * refuses it. The bytes leave the queue only once the answer is sent: a READ
 * has no deadline at sysfs, so one whose answer was not sent -- sysfs's queue
 * was full -- is held again with its bytes and answered after the vt's next
 * wake. */
static void vt_tty_answer_read(vt_ttydev_t* dev, const wasmos_sys_sysfs_stream_t* req) {
    uint8_t chunk[VT_TTYDEV_QUEUE];
    uint32_t cap = req->len < VT_TTYDEV_QUEUE ? req->len : VT_TTYDEV_QUEUE;
    uint32_t n = vt_ttydev_peek(dev, chunk, cap);
    int sent;
    if (n > 0u && wasmos_xfer_buffer_write(req->data_buffer, chunk, (int32_t)n, 0) != 0) {
        sent = vt_tty_answer(req, WASMOS_ERR_FS_BUFFER, 0);
    } else if ((sent = vt_tty_answer(req, 0, n)) != 0) {
        vt_ttydev_drop(dev, n);
    }
    if (!sent) {
        vt_tty_hold_read(dev, req);
    }
}

/* Answer every waiting READ that can be: input was committed or a slot hung
 * up while the last message was handled. */
static void vt_tty_flush_reads(void) {
    for (vt_ttydev_t* dev = g_ttydevs.head; dev; dev = dev->next) {
        if (!dev->waiting || !vt_ttydev_ready(dev)) {
            continue;
        }
        wasmos_sys_sysfs_stream_t req;
        memset(&req, 0, sizeof(req));
        req.type = SYSFS_STREAM_READ_REQ;
        req.source = dev->sysfs_ep;
        req.request_id = dev->wait.request_id;
        req.stream = dev->stream;
        req.data_buffer = dev->wait.data_buffer;
        req.len = dev->wait.len;
        dev->waiting = 0;
        vt_tty_answer_read(dev, &req);
    }
}

/* OPEN binds a descriptor to the opener's controlling slot, which the kernel
 * reports (console_ctty_of); an opener of 0 -- not named by fs-manager -- or a
 * process with no controlling slot is refused. */
static void vt_tty_open(const wasmos_sys_sysfs_stream_t* req) {
    uint32_t ctty = 0;
    if (req->opener_context == 0u ||
        wasmos_console_ctty_of((int32_t)req->opener_context, &ctty) != 0 || ctty == 0u ||
        !vt_slots_get(&g_slots, ctty)) {
        (void)vt_tty_answer(req, WASMOS_ERR_VT_NO_TTY_FOR_SOURCE, 0);
        return;
    }
    if (!vt_ttydev_open(&g_ttydevs, req->source, req->stream, ctty)) {
        (void)vt_tty_answer(req, WASMOS_ERR_VT_TTY_NO_MEMORY, 0);
        return;
    }
    (void)vt_tty_answer(req, 0, 0);
}

/* WRITE puts the bytes on the descriptor's slot as its writer's console output
 * goes: after what the console ring already holds, and rendered as a console
 * drain renders, the grid repainted once afterwards (vt_render_active, from
 * the loop) rather than cell by cell. */
static void vt_tty_write(vt_ttydev_t* dev, const wasmos_sys_sysfs_stream_t* req) {
    uint8_t chunk[128];
    uint32_t done = 0;
    int32_t code = 0;
    if (dev->hung_up) {
        (void)vt_tty_answer(req, WASMOS_ERR_VT_TTY_HUNG_UP, 0);
        return;
    }
    vt_drain_klog_ring();
    while (done < req->len) {
        uint32_t n = req->len - done < sizeof(chunk) ? req->len - done : (uint32_t)sizeof(chunk);
        if (wasmos_xfer_buffer_read(req->data_buffer, chunk, (int32_t)n, (int32_t)done) != 0) {
            code = done > 0u ? 0 : WASMOS_ERR_FS_BUFFER;
            break;
        }
        vt_slot_write(dev->slot, chunk, n);
        done += n;
    }
    (void)vt_tty_answer(req, code, done);
}

static void vt_tty_on_stream(void* user, const wasmos_sys_sysfs_stream_t* req) {
    (void)user;
    if (req->token != VT_SYSFS_TOKEN_DEV_TTY) {
        (void)vt_tty_answer(req, WASMOS_ERR_SYSFS_NODE_GONE, 0);
        return;
    }
    if (req->type == SYSFS_STREAM_OPEN_REQ) {
        vt_tty_open(req);
        return;
    }
    vt_ttydev_t* dev = vt_ttydev_find(&g_ttydevs, req->source, req->stream);
    if (req->type == SYSFS_STREAM_CLOSE_REQ) {
        /* A READ the descriptor held is dropped: sysfs has failed it. */
        if (dev) {
            vt_ttydev_close(&g_ttydevs, dev);
        }
        (void)vt_tty_answer(req, 0, 0);
        return;
    }
    if (!dev) {
        (void)vt_tty_answer(req, WASMOS_ERR_FS_BAD_FD, 0);
        return;
    }
    if (req->type == SYSFS_STREAM_WRITE_REQ) {
        vt_tty_write(dev, req);
        return;
    }
    if (req->type != SYSFS_STREAM_READ_REQ) {
        (void)vt_tty_answer(req, WASMOS_ERR_SYSFS_BAD_REQUEST, 0);
        return;
    }
    if (dev->waiting) {
        (void)vt_tty_answer(req, WASMOS_ERR_FS_BUSY, 0);
        return;
    }
    if (vt_ttydev_ready(dev)) {
        vt_tty_answer_read(dev, req);
        return;
    }
    /* Nothing typed yet: the READ waits, with no deadline, for the next
     * committed byte, the slot's hangup, or the descriptor's CLOSE. */
    vt_tty_hold_read(dev, req);
}

/* Start serving /dev/tty and /sys/tty. A failure leaves /sys/devices/char/tty
 * and /sys/tty absent and the terminal itself unaffected. */
static void vt_tty_init(int32_t proc_endpoint) {
    g_sysfs_ep = wasmos_ipc_create_endpoint();
    if (g_sysfs_ep < 0) {
        printf("[vt] sysfs endpoint create failed; /dev/tty and /sys/tty stay absent\n");
        return;
    }
    /* Parked on through g_loop's select set, so the owner loop's own is not
     * needed. The endpoint joins that set directly, not as one of g_loop's
     * endpoints, so g_loop never takes the owner's messages; it joins last,
     * once the owner is set up, so an endpoint nobody drains never wakes the
     * vt. */
    wasmos_sys_event_loop_init(&g_sysfs_loop, g_sysfs_ep, VT_SYSFS_LOOP_REQ_BASE);
    if (g_sysfs_loop.select_id >= 0) {
        (void)wasmos_ipc_select_destroy(g_sysfs_loop.select_id);
        g_sysfs_loop.select_id = -1;
    }
    if (wasmos_sys_sysfs_owner_init(&g_sysfs_owner,
                                    &g_sysfs_loop,
                                    proc_endpoint,
                                    vt_tty_on_render,
                                    vt_tty_on_replay,
                                    vt_tty_on_refused,
                                    0) != 0 ||
        wasmos_sys_sysfs_owner_serve_streams(&g_sysfs_owner, vt_tty_on_stream) != 0 ||
        g_loop.select_id <= 0 || wasmos_ipc_select_add(g_loop.select_id, g_sysfs_ep) != 0) {
        printf("[vt] sysfs owner init failed; /dev/tty and /sys/tty stay absent\n");
        g_sysfs_ep = -1;
    }
}

/* Serve what reached the /dev/tty endpoint, then answer the READs that input
 * committed meanwhile made answerable. */
static void vt_tty_poll(void) {
    if (g_sysfs_ep >= 0) {
        (void)wasmos_sys_event_loop_drain(&g_sysfs_loop, 16);
    }
    vt_tty_flush_reads();
}

/* ------------------------------------------------------- client traffic */

/* The vt reaches a master's buffers as a grantee and its doorbell as a grant
 * holder (vt_pty_xfer_t). */
static int vt_xfer_read(void* user, int32_t buffer, void* dst, uint32_t len, int32_t offset) {
    (void)user;
    return wasmos_xfer_buffer_read(buffer, dst, (int32_t)len, offset);
}

static int vt_xfer_lent_by(void* user, int32_t buffer, uint32_t lender_context, uint32_t rights) {
    (void)user;
    return wasmos_xfer_buffer_lent_by(buffer, (int32_t)lender_context, (int32_t)rights);
}

/* The borrow is the one the kernel says the lender granted
 * (xfer_buffer_lent_borrow), never an id the master names, and its object
 * must hold the bytes the descriptor states, and no more than their last page
 * (vt_pty_ring_object_fits), before it is mapped: the window covers the whole
 * object and the vt's memory never gets its range back
 * (docs/architecture/12-dma-transfers.md). */
static int vt_xfer_map(void* user, int32_t buffer, uint32_t lender_context, uint32_t bytes,
                       void** out_base, int32_t* out_borrow) {
    (void)user;
    const int32_t rights = WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE;
    int32_t borrow = wasmos_xfer_buffer_lent_borrow(buffer, (int32_t)lender_context, rights);
    if (borrow <= 0) {
        return borrow < 0 ? borrow : WASMOS_ERR_VT_PTY_NOT_LENT;
    }
    int32_t size = wasmos_xfer_buffer_borrow_size(borrow);
    if (size < 0) {
        return size;
    }
    if (!vt_pty_ring_object_fits((uint32_t)size, bytes)) {
        return WASMOS_ERR_VT_PTY_BAD_STREAM;
    }
    int32_t offset = wasmos_xfer_buffer_map_borrow(borrow, rights);
    if (offset < 0) {
        return offset;
    }
    *out_base = ptr_cast(void, (uint32_t)offset);
    *out_borrow = borrow;
    return 0;
}

static void vt_xfer_unmap(void* user, int32_t borrow) {
    (void)user;
    (void)wasmos_xfer_buffer_unmap_borrow(borrow);
}

static int vt_xfer_notify(void* user, int32_t endpoint) {
    (void)user;
    return wasmos_ipc_notify(endpoint);
}

static int vt_xfer_owner(void* user, int32_t endpoint, uint32_t* out_context) {
    (void)user;
    int32_t context = wasmos_ipc_endpoint_owner(endpoint);
    if (context <= 0) {
        return WASMOS_ERR_VT_PTY_BAD_STREAM;
    }
    *out_context = (uint32_t)context;
    return 0;
}

static const vt_pty_xfer_t g_pty_xfer = {
    .read = vt_xfer_read,
    .lent_by = vt_xfer_lent_by,
    .map = vt_xfer_map,
    .unmap = vt_xfer_unmap,
    .notify = vt_xfer_notify,
    .owner = vt_xfer_owner,
    .user = 0,
};

/* g_pty_bell rang: a master drained its ring. */
static void vt_on_pty_bell(void* user) {
    (void)user;
    vt_slots_pty_space(&g_slots);
}

/* The SGR colour parameter of palette index `index` (0..15, the base-16
 * palette in ANSI order, wasmos/term_cell.h) for a foreground (base 30) or
 * background (base 40): indices 8..15 are the bright colours, 60 above. */
static uint32_t vt_sgr_colour(uint8_t index, uint32_t base) {
    return base + (index & 7u) + (index >= 8u ? 60u : 0u);
}

/* VT_IPC_SET_ATTR_REQ: the colours and attributes the slot's next output is
 * drawn in, set as the program would set them, with an SGR fed to its
 * terminal: bold from attr bit 0 (WASMOS_TERM_ATTR_BOLD), a colour above 15
 * left as it is. A text slot's SGR goes to the terminal only, not to serial:
 * it is the slot's state, not output. A pseudo slot's terminal is its
 * master's, so the SGR goes into its stream. */
static void vt_slot_set_attr(vt_slot_t* slot, uint8_t fg, uint8_t bg, uint8_t attr) {
    char sgr[24];
    int n = snprintf(sgr, sizeof(sgr), "\x1b[%u", (attr & WASMOS_TERM_ATTR_BOLD) ? 1u : 22u);
    if (fg <= 15u) {
        n += snprintf(sgr + n, sizeof(sgr) - (size_t)n, ";%u", (unsigned)vt_sgr_colour(fg, 30u));
    }
    if (bg <= 15u) {
        n += snprintf(sgr + n, sizeof(sgr) - (size_t)n, ";%u", (unsigned)vt_sgr_colour(bg, 40u));
    }
    n += snprintf(sgr + n, sizeof(sgr) - (size_t)n, "m");
    if (slot->kind == VT_SLOT_PSEUDO) {
        vt_slots_pty_output(&g_slots, slot, (const uint8_t*)sgr, (uint32_t)n);
        return;
    }
    vt_feed_flush();
    wasmos_term_input(slot->tty.term, (const uint8_t*)sgr, (uint32_t)n);
}

/* Every message no intent or watch claims: client requests and notifications.
 * The console ring is drained first, so kernel output that preceded a message is
 * rendered before whatever the message produces. */
static void vt_on_message(void* user, const wasmos_ipc_message_t* message) {
    wasmos_ipc_message_t msg = *message;
    (void)user;
    vt_drain_klog_ring();
    switch ((uint32_t)msg.type) {
    case VT_IPC_SERIAL_INPUT_REQ: {
        /* COM1 RX from the serial driver -> the serial-bound slot's input
         * queue (line discipline), regardless of which slot is visible.
         * arg0[27:24] = byte count (1-4), argN[7:0] = the bytes. */
        int32_t args[4] = {msg.arg0, msg.arg1, msg.arg2, msg.arg3};
        int count = (args[0] >> 24) & 0xF;
        if (count > 4)
            count = 4;
        args[0] &= 0xFF;
        for (int i = 0; i < count; ++i) {
            vt_input_handle_char(g_serial_tty, (uint8_t)(args[i] & 0xFF));
        }
        break;
    }

    case SERIAL_IPC_SUBSCRIBE_RESP:
        /* Ack of the VT's serial subscription; nothing to do. */
        break;

    case VT_IPC_SET_ATTR_REQ: {
        vt_slot_t* source_slot = vt_slots_find_endpoint(&g_slots, msg.source);
        if (!source_slot) {
            if (msg.source >= 0 && msg.request_id != 0) {
                (void)vt_ipc_reply_retry(
                    msg.source, VT_IPC_ERROR, msg.request_id, WASMOS_ERR_VT_NO_TTY_FOR_SOURCE, 0);
            }
            break;
        }
        vt_slot_set_attr(source_slot,
                         (uint8_t)(msg.arg0 & 0xFF),
                         (uint8_t)(msg.arg1 & 0xFF),
                         (uint8_t)(msg.arg2 & 0xFF));
        if (msg.source >= 0 && msg.request_id != 0) {
            (void)vt_ipc_reply_retry(msg.source, VT_IPC_RESP, msg.request_id, 0, 0);
        }
        break;
    }

    case VT_IPC_SWITCH_TTY: {
        vt_slot_t* gui = vt_slots_get(&g_slots, 0);
        if (msg.arg0 == 0 && msg.source >= 0 && gui && gui->reader_ep < 0) {
            /* The first client to take vt-0 (the compositor, at startup)
             * becomes its key/visibility sink; the vt forwards decoded keys
             * (VT_IPC_KEY_FORWARD) and visibility (VT_IPC_VIS_NOTIFY) there.
             * A later `tty 0` (e.g. from a CLI switching the visible slot
             * back) must NOT reclaim it, or those notifies would misroute. */
            gui->reader_ep = msg.source;
        }
        int32_t sw = vt_switch_tty((uint32_t)msg.arg0);
        if (sw == 0 && (uint32_t)msg.arg0 != 0u) {
            /* A text slot the user just made visible needs a shell to type
             * into; the first switch to it is what creates one. */
            vt_spawn_cli_for_slot((uint32_t)msg.arg0);
        }
        if (msg.source >= 0 && msg.request_id != 0) {
            (void)vt_ipc_reply_retry(msg.source,
                                     (sw == 0) ? VT_IPC_RESP : VT_IPC_ERROR,
                                     msg.request_id,
                                     (sw == 0) ? (int32_t)g_switch_generation : sw,
                                     (int32_t)g_active_tty);
        }
        break;
    }

    case VT_IPC_VIS_RELEASED:
        /* The compositor has stopped drawing and its last frame is in the
         * framebuffer: repaint the text slot over it. Only from the vt-0 key
         * sink and only for the current switch; a release for an older switch,
         * or arriving once vt-0 is visible again, changes nothing. */
        if (msg.source >= 0 && msg.source == vt_gfx_sink() &&
            (uint32_t)msg.arg0 == g_switch_generation && !g_switch_barrier) {
            vt_fb_repaint();
        }
        break;

    case VT_IPC_BIND_SERIAL_REQ: {
        /* The serial-bound slot is independent of the visible one: serial RX
         * reaches this slot no matter what is on screen (see doc 19, "two
         * independent selectors"). */
        int32_t tty_id = msg.arg0;
        int32_t rc = 0;
        vt_slot_t* target = vt_slots_from_ipc(&g_slots, tty_id);
        /* Only a text slot is rendered by the vt, so only a text slot can be
         * rendered down a serial line. */
        if (!target) {
            rc = WASMOS_ERR_VT_BAD_TTY_ID;
        } else {
            rc = vt_slot_may_bind_serial(target);
        }
        if (rc == WASMOS_OK) {
            g_serial_tty = (uint32_t)tty_id;
            /* Same reason as a switch: a serial line bound to a slot with no
             * shell has nothing to answer it. */
            vt_spawn_cli_for_slot(g_serial_tty);
        }
        if (msg.source >= 0 && msg.request_id != 0) {
            (void)vt_ipc_reply_retry(msg.source,
                                     (rc == 0) ? VT_IPC_RESP : VT_IPC_ERROR,
                                     msg.request_id,
                                     (rc == 0) ? (int32_t)g_serial_tty : rc,
                                     0);
        }
        break;
    }

    case VT_IPC_GET_ACTIVE_TTY:
        if (msg.source >= 0 && msg.request_id != 0) {
            (void)vt_ipc_reply_retry(msg.source,
                                     VT_IPC_RESP,
                                     msg.request_id,
                                     (int32_t)g_switch_generation,
                                     (int32_t)g_active_tty);
        }
        break;

    case VT_IPC_REGISTER_WRITER: {
        if (msg.source < 0 || msg.request_id == 0) {
            break;
        }
        int32_t tty_id = msg.arg0;
        vt_slot_t* target = vt_slots_from_ipc(&g_slots, tty_id);
        if (!target) {
            (void)vt_ipc_reply_retry(
                msg.source, VT_IPC_ERROR, msg.request_id, WASMOS_ERR_VT_BAD_TTY_ID, 0);
            break;
        }
        uint32_t idx = (uint32_t)tty_id;
        vt_peer_t peer = {0u, 0u};
        if (vt_slot_needs_peer(target, msg.source, 0)) {
            peer = vt_peer_of(msg.source);
        }
        int32_t previous = target->writer_ep;
        int status = vt_slot_register_writer(target, msg.source, &peer);
        if (status != WASMOS_OK) {
            (void)vt_ipc_reply_retry(msg.source, VT_IPC_ERROR, msg.request_id, status, 0);
            break;
        }
        if (previous >= 0 && previous != msg.source) {
            /* The earlier writer is replaced, not refused: its process may
             * have ended without unregistering, and a restarted shell must
             * still get its slot (vt_slot_register_writer). */
            vt_trace_mark(VT_TRACE_WRITER_CONFLICT,
                          (uint16_t)(idx & 0x0FFFu),
                          (uint16_t)((uint32_t)msg.source & 0x0FFFu));
        }
        vt_trace_mark(VT_TRACE_WRITER_OK,
                      (uint16_t)(idx & 0x0FFFu),
                      (uint16_t)((uint32_t)msg.source & 0x0FFFu));
        (void)vt_ipc_reply_retry(
            msg.source, VT_IPC_RESP, msg.request_id, (int32_t)g_switch_generation, tty_id);
        break;
    }

    case VT_IPC_READ_REQ: {
        if (msg.source < 0 || msg.request_id == 0) {
            break;
        }
        int32_t tty_id = msg.arg0;
        vt_slot_t* target = vt_slots_from_ipc(&g_slots, tty_id);
        if (!target) {
            (void)vt_ipc_reply_retry(
                msg.source, VT_IPC_ERROR, msg.request_id, WASMOS_ERR_VT_BAD_TTY_ID, 0);
            break;
        }
        vt_peer_t peer = {0u, 0u};
        if (vt_slot_needs_peer(target, msg.source, 1)) {
            peer = vt_peer_of(msg.source);
        }
        int status = vt_slot_claim_reader(target, msg.source, &peer);
        if (status != WASMOS_OK) {
            (void)vt_ipc_reply_retry(msg.source, VT_IPC_ERROR, msg.request_id, status, 0);
            break;
        }
        uint8_t ch = 0;
        if (vt_ldisc_pop(&target->tty, &ch) == 0) {
            (void)vt_ipc_reply_retry(msg.source, VT_IPC_RESP, msg.request_id, 0, (int32_t)ch);
        } else {
            (void)vt_ipc_reply_retry(msg.source, VT_IPC_RESP, msg.request_id, 1, 0);
        }
        break;
    }

    case VT_IPC_SET_MODE_REQ: {
        if (msg.source < 0 || msg.request_id == 0) {
            break;
        }
        vt_slot_t* source_slot = vt_slots_find_endpoint(&g_slots, msg.source);
        if (!source_slot) {
            (void)vt_ipc_reply_retry(
                msg.source, VT_IPC_ERROR, msg.request_id, WASMOS_ERR_VT_NO_TTY_FOR_SOURCE, 0);
            break;
        }
        uint8_t mode = (uint8_t)(msg.arg0 & (VT_INPUT_MODE_CANONICAL | VT_INPUT_MODE_ECHO));
        vt_ldisc_set_mode(&source_slot->tty, mode);
        (void)vt_ipc_reply_retry(
            msg.source, VT_IPC_RESP, msg.request_id, (int32_t)mode, (int32_t)source_slot->number);
        break;
    }

    case VT_PTY_OPEN_REQ: {
        if (msg.source < 0 || msg.request_id == 0) {
            break;
        }
        int status = WASMOS_OK;
        uint32_t owner = vt_context_of(msg.source);
        vt_slot_t* slot = vt_slots_open_pseudo(&g_slots, owner, &status);
        if (!slot) {
            (void)vt_ipc_reply_retry(msg.source, VT_IPC_ERROR, msg.request_id, status, 0);
            break;
        }
        /* Registered before any path below can close it again, so every
         * close is matched by the unregister vt_pty_forget queues. */
        slot->pty_owner_pid = vt_pid_of_endpoint(0, msg.source);
        vt_sysfs_publish_slot(slot);
        /* The kernel learns the owner before the master does, so the master's
         * first spawn pinned to the slot is accepted (pty_registry.h). A slot
         * the kernel cannot record could never get a shell. */
        if (wasmos_console_pty_owner_set((int32_t)slot->number, (int32_t)owner) != 0) {
            vt_slots_close_pseudo(&g_slots, slot, &g_pty_close);
            (void)vt_ipc_reply_retry(
                msg.source, VT_IPC_ERROR, msg.request_id, WASMOS_ERR_VT_PTY_NO_SLOT, 0);
            break;
        }
        /* The reply is also what makes the master's end reach the vt: a
         * hangup is owed only to endpoints that were sent to (doc 09, "Peer
         * Hangup"). A slot whose number never reached its master is closed. */
        if (vt_ipc_reply_retry(msg.source, VT_IPC_RESP, msg.request_id, (int32_t)slot->number, 0) !=
            0) {
            vt_slots_close_pseudo(&g_slots, slot, &g_pty_close);
        }
        break;
    }

    case VT_PTY_INPUT_REQ: {
        if (msg.source < 0 || msg.request_id == 0) {
            break;
        }
        uint32_t taken = 0;
        int status = vt_slots_pty_input(
            &g_slots, &g_ldisc, vt_context_of(msg.source), msg.arg0, msg.arg1, msg.arg2, &taken);
        if (status != WASMOS_OK) {
            (void)vt_ipc_reply_retry(msg.source, VT_IPC_ERROR, msg.request_id, status, 0);
            break;
        }
        (void)vt_ipc_reply_retry(msg.source, VT_IPC_RESP, msg.request_id, (int32_t)taken, 0);
        break;
    }

    case VT_PTY_CLOSE_REQ: {
        if (msg.source < 0 || msg.request_id == 0) {
            break;
        }
        int status = WASMOS_OK;
        vt_slot_t* slot =
            vt_slots_pty_lookup(&g_slots, msg.arg0, vt_context_of(msg.source), &status);
        if (!slot) {
            (void)vt_ipc_reply_retry(msg.source, VT_IPC_ERROR, msg.request_id, status, 0);
            break;
        }
        vt_slots_close_pseudo(&g_slots, slot, &g_pty_close);
        (void)vt_ipc_reply_retry(msg.source, VT_IPC_RESP, msg.request_id, msg.arg0, 0);
        break;
    }

    case VT_PTY_STREAM_REQ: {
        if (msg.source < 0 || msg.request_id == 0) {
            break;
        }
        /* The master reports room by ringing the vt's bell, which it learns
         * from this reply, so a vt without one refuses the stream. Only a
         * master whose stream was attached is granted the bell, before the
         * reply names it. A grant that fails then answers PTY_BAD_STREAM and
         * the slot keeps the stream: its output waits in the backlog, which
         * no ring of the master can flush, until the master streams again or
         * closes the slot. */
        int status = g_pty_bell >= 0
                         ? vt_slots_pty_stream(
                               &g_slots, vt_context_of(msg.source), msg.arg0, msg.arg1, msg.arg2)
                         : WASMOS_ERR_VT_PTY_BAD_STREAM;
        if (status == WASMOS_OK && wasmos_ipc_notify_grant(g_pty_bell, msg.source) != 0) {
            status = WASMOS_ERR_VT_PTY_BAD_STREAM;
        }
        (void)vt_ipc_reply_retry(msg.source,
                                 status == WASMOS_OK ? VT_IPC_RESP : VT_IPC_ERROR,
                                 msg.request_id,
                                 status == WASMOS_OK ? g_pty_bell : status,
                                 0);
        break;
    }

    case VT_PTY_WINSIZE_REQ: {
        if (msg.source < 0 || msg.request_id == 0) {
            break;
        }
        uint32_t number = 0;
        int status = vt_slots_pty_winsize(
            &g_slots, vt_context_of(msg.source), msg.arg0, msg.arg1, msg.arg2, &number);
        (void)vt_ipc_reply_retry(msg.source,
                                 status == WASMOS_OK ? VT_IPC_RESP : VT_IPC_ERROR,
                                 msg.request_id,
                                 status == WASMOS_OK ? (int32_t)number : status,
                                 0);
        break;
    }

    case VT_IPC_SET_KEYMAP_REQ: {
        if (msg.source < 0 || msg.request_id == 0) {
            break;
        }
        const int32_t status = vt_keymap_set(&msg);
        if (status != 0) {
            (void)vt_ipc_reply_retry(msg.source, VT_IPC_ERROR, msg.request_id, status, 0);
            break;
        }
        g_keymap_reply_ep = msg.source;
        g_keymap_request_id = msg.request_id;
        break;
    }

    case VT_IPC_GET_WINSIZE_REQ: {
        if (msg.source < 0 || msg.request_id == 0) {
            break;
        }
        vt_peer_t peer = vt_peer_of(msg.source);
        vt_slot_t* slot = peer.known ? vt_slots_get(&g_slots, peer.ctty) : 0;
        uint16_t cols = 0;
        uint16_t rows = 0;
        int status = slot ? vt_slot_winsize(slot, &cols, &rows) : WASMOS_ERR_VT_NO_TTY_FOR_SOURCE;
        (void)vt_ipc_reply_retry(msg.source,
                                 status == WASMOS_OK ? VT_IPC_RESP : VT_IPC_ERROR,
                                 msg.request_id,
                                 status == WASMOS_OK ? (int32_t)cols : status,
                                 (int32_t)rows);
        break;
    }

    case VT_IPC_KLOG_NOTIFY:
        /* The kernel's console-ring doorbell.  Waking the loop is its entire
         * purpose -- the ring was drained above -- so there is nothing to do
         * here and nothing to reply to. */
        break;

    case KBD_IPC_KEY_NOTIFY:
        vt_handle_key_notify(msg.arg0, msg.arg1, msg.arg2);
        break;

    case KBD_IPC_SUBSCRIBE_RESP:
        break;

    case FBTEXT_IPC_GEOMETRY_CHANGED:
        /* The bound framebuffer changed its mode: the driver blits at the new
         * column count from now on, so the grids follow before the repaint. */
        if (g_fb_ep >= 0 && msg.source == g_fb_ep) {
            vt_apply_geometry(msg.arg0, msg.arg1);
            vt_fb_repaint();
        }
        break;

    case WASMOS_IPC_HANGUP:
        /* Sent by the kernel only; arg0 names the peer endpoint whose
         * process ended and arg1 that process's context. A master's end
         * closes its pseudo slots (vt_slots_release_owner is idempotent, as a
         * context's hangup can arrive once per endpoint). */
        vt_on_peer_gone(msg.arg0);
        (void)vt_slots_release_owner(&g_slots, (uint32_t)msg.arg1, &g_pty_close);
        break;

    default:
        if (msg.source >= 0 && msg.request_id != 0) {
            (void)vt_ipc_reply_retry(
                msg.source, VT_IPC_ERROR, msg.request_id, WASMOS_ERR_VT_UNSUPPORTED_REQUEST, 0);
        }
        break;
    }
}

/* Service entry point.  Allocates the per-slot cell grids, registers "vt",
 * starts watching its peers, attaches the klog ring, signals readiness, then
 * serves IPC forever from the event loop.  Never returns except on an init
 * failure, whose packed code (abi/errors.yaml) is the vt's exit status.
 * g_switch_generation is a monotonic counter bumped on every TTY switch; writes
 * whose request_id carries a stale generation are dropped. */
WASMOS_WASM_EXPORT int32_t initialize(void) {
    /* The proc endpoint comes from the spawn-info contract; the entry args are
     * unused and the parameter is overwritten. A failure returns its packed
     * code from abi/errors.yaml as the vt's exit status. */
    int32_t proc_endpoint = wasmos_startup_proc_endpoint();

    g_vt_ep = wasmos_ipc_create_endpoint();
    if (g_vt_ep < 0) {
        return WASMOS_ERR_DRIVER_ENDPOINT_CREATE;
    }
    wasmos_sys_event_loop_init(&g_loop, g_vt_ep, VT_LOOP_REQ_BASE);
    (void)wasmos_sys_event_set_default(&g_loop, vt_on_message, 0);

    /* Grids first, at the default geometry: output can arrive before the
     * framebuffer reports its own. */
    int32_t slots_rc = vt_slots_init(&g_slots, VT_FIXED_SLOTS, 0u, vt_term_reply, &g_pty_xfer);
    if (slots_rc != WASMOS_OK) {
        printf("[vt] cannot allocate the slot table: %d\n", (int)slots_rc);
        return slots_rc;
    }
    vt_init_ttys();

    vt_debug_delay_register();
    if (vt_register(proc_endpoint) != 0) {
        printf("[vt] cannot register \"vt\"\n");
        return WASMOS_ERR_DRIVER_REGISTER;
    }
    if (wasmos_sys_svc_watch_set_init(&g_watches, &g_loop, proc_endpoint) != 0) {
        printf("[vt] cannot set up service watches\n");
        return WASMOS_ERR_DRIVER_EVENT_LOOP;
    }
    vt_start_watch(&g_watch_fb, "fb", vt_on_fb_bound);
    vt_start_watch(&g_watch_kbd, "kbd", vt_on_kbd_bound);
    vt_start_watch(&g_watch_sin, "sin", vt_on_sin_bound);
    vt_keymap_init(&g_km);
    vt_keys_init(&g_keys);
    vt_keymap_load_init(
        &g_keymap, &g_loop, VT_KEYMAP_DEFAULT, vt_parse_keymap, vt_keymap_switched, 0);
    vt_start_watch(&g_watch_fs, "fs.vfs", vt_on_fs_bound);
    vt_tty_init(proc_endpoint);

    /* Without the bell the pseudo slots have no way to hear of room in a
     * full ring, so VT_PTY_STREAM_REQ is refused; everything else works.
     * TODO(#1217): no host call releases an endpoint, so a bell the loop
     * cannot watch stays the vt's, unused and charged to its endpoint quota,
     * until the vt ends. */
    uint32_t bell = 0;
    if (wasmos_ipc_notification_create(&bell) == 0) {
        if (wasmos_sys_event_loop_add_doorbell(&g_loop, (int32_t)bell, vt_on_pty_bell, 0) == 0) {
            g_pty_bell = (int32_t)bell;
        } else {
            printf("[vt] cannot watch the pseudo-slot doorbell\n");
        }
    }

    /* Bring up the VT-owned console ring (small, cheap overlay — see
     * vt_klog_ring_init).  The loop below drains it after every wake, and the
     * kernel's VT_IPC_KLOG_NOTIFY doorbell is itself such a wake, so pending
     * output reaches its slot and serial without polling. */
    vt_klog_ring_init();

    /* Sent after the registration: the process manager serves one sender in
     * order, so "vt" is registered by the time anyone sees the vt ready. */
    (void)wasmos_sys_intent_send(
        &g_loop, proc_endpoint, g_vt_ep, PROC_IPC_NOTIFY_READY, 0, 0, 0, 0, vt_on_ready_ack, 0, 0);

    /* Kept for the lazy per-slot shells; the console slot's shell comes from
     * sysinit. */
    g_proc_ep = proc_endpoint;

    /* One message per poll, so echo produced while handling it, and whatever the
     * drain left under a full buffer, reaches serial before the VT parks again.
     * The poll parks untimed: a timed select set strands serial input under
     * WARP. */
    for (;;) {
        (void)wasmos_sys_event_loop_poll(&g_loop, 1);
        vt_drain_klog_ring();
        vt_tty_poll();
        vt_render_active();
        vt_serial_flush();
    }
}
