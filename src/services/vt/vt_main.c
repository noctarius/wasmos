/* vt_main.c - virtual terminal service: owns the slot table (vt_slots.h),
 * each slot a terminal with VT100/ANSI emulation; decodes every keyboard event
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
 *                          colour above 15 is ignored, attr is taken as-is.
 *                          RESP arg0=0.
 *   VT_IPC_SWITCH_TTY      arg0=slot.  RESP arg0=the new switch generation,
 *                          arg1=the now-visible slot.
 *   VT_IPC_GET_ACTIVE_TTY  RESP arg0=switch generation, arg1=visible slot.
 *   VT_IPC_REGISTER_WRITER arg0=slot.  RESP arg0=switch generation, arg1=slot.
 *   VT_IPC_SET_MODE_REQ    arg0=VT_INPUT_MODE_* bits (other bits are masked
 *                          off).  RESP arg0=the mode applied, arg1=the slot.
 *   VT_IPC_BIND_SERIAL_REQ arg0=slot (>= 1).  Moves the serial console to that
 *                          slot, independently of the visible one.  RESP
 *                          arg0=the bound slot.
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
#include "vt_ttydev.h"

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
/* /dev/tty (docs/architecture/40-sysfs.md, "`tty`"): vt owns the sysfs STREAM
 * devices/char/tty through the libsys owner helper, on an endpoint of its own
 * (the helper's loop serves nothing but the owner). g_vt_ep's select set also
 * watches g_sysfs_ep, so the main loop's park wakes for it and the owner loop
 * is drained after every poll. */
#define VT_SYSFS_LOOP_REQ_BASE 0x7D000000
#define VT_TTY_TOKEN 1u
static int32_t g_sysfs_ep = -1;
static wasmos_sys_event_loop_t g_sysfs_loop;
static wasmos_sys_sysfs_owner_t g_sysfs_owner;
static vt_ttydevs_t g_ttydevs;
static uint32_t g_switch_generation = 1;
static uint8_t g_switch_barrier = 0;
/* Suppresses per-cell rendering while a batch of bytes is written to a slot.  The
 * caller repaints the whole grid with one blit afterwards, which is what keeps a
 * klog burst from becoming one IPC per character. */
static uint8_t g_render_defer = 0;
static uint8_t g_ctrl_down = 0;
static uint8_t g_shift_down = 0;
static uint8_t g_altgr_down = 0;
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

/* Bulk grid blit: a shared xfer-buffer holding the visible slot's cell grid,
 * granted READ to the framebuffer driver.  A tty switch repaints the whole
 * screen with a single FBTEXT_IPC_BLIT_GRID_REQ; one cell-write IPC per cell
 * storms the driver's queue and wedges switching under SMP.  Sized for the
 * maximum grid so it survives any geometry. */
#define VT_BLIT_MAX_CELLS ((uint32_t)VT_MAX_COLS * (uint32_t)VT_MAX_ROWS)
static fbtext_blit_cell_t* g_blit_grid = 0; /* VT-side mapped write pointer */
static int32_t g_blit_ready = 0;
static int32_t g_blit_bid = -1; /* the buffer behind g_blit_grid, -1 when none */
_Static_assert(VT_FIXED_SLOTS == VT_CONSOLE_FIXED_SLOTS,
               "the kernel's pin check counts the same fixed slots as the vt");
_Static_assert(sizeof(fbtext_blit_cell_t) == sizeof(vt_cell_t),
               "blit cell must match vt_cell_t so the grid copies without conversion");
/* A fetch copies the slot's cells into the master's grid as they are. */
_Static_assert(sizeof(vt_pty_cell_t) == sizeof(vt_cell_t) &&
                   offsetof(vt_pty_cell_t, ch) == offsetof(vt_cell_t, ch) &&
                   offsetof(vt_pty_cell_t, fg) == offsetof(vt_cell_t, fg) &&
                   offsetof(vt_pty_cell_t, bg) == offsetof(vt_cell_t, bg) &&
                   offsetof(vt_pty_cell_t, attr) == offsetof(vt_cell_t, attr),
               "a pseudo slot's grid cell must match vt_cell_t field for field");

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

static uint32_t vt_pack_cell_colors(const vt_cell_t* cell) {
    if (!cell) {
        return 0u;
    }
    return ((uint32_t)(cell->fg & 0x0Fu) << 8) | (uint32_t)(cell->bg & 0x0Fu);
}

static uint32_t vt_cell_index(const vt_tty_t* tty, uint16_t row, uint16_t col) {
    return (uint32_t)row * tty->cols + (uint32_t)col;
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

static void vt_render_cell(const vt_tty_t* tty, uint16_t row, uint16_t col);
static void vt_draw_tty0_hint(void);

/* Whether a write to `tty_index` should paint the framebuffer as it goes: only
 * the visible slot renders, never during a switch (the replay repaints it), and
 * never while a batch is deferring to a closing blit. */
static uint8_t vt_render_live(uint32_t tty_index) {
    return (uint8_t)((tty_index == g_active_tty) && !g_switch_barrier && !g_render_defer);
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

static int vt_fb_send(uint32_t type, int32_t arg0, int32_t arg1, int32_t arg2, int32_t arg3) {
    if (g_fb_ep < 0 || g_vt_ep < 0) {
        return -1;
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
        /* FIXME: persistent queue-full means framebuffer service is stalled;
         * drop this update so VT input handling stays responsive. */
        if (++tries >= VT_FB_SEND_RETRIES) {
            return IPC_ERR_FULL;
        }
        (void)wasmos_sched_yield();
    }
}

static int vt_fb_send_switch(uint32_t type, int32_t arg0, int32_t arg1, int32_t arg2,
                             int32_t arg3) {
    if (g_fb_ep < 0 || g_vt_ep < 0) {
        return -1;
    }
    uint32_t tries = 0;
    uint32_t max_tries =
        (type == FBTEXT_IPC_CELL_WRITE_REQ) ? VT_FB_SWITCH_CELL_RETRIES : VT_FB_SWITCH_CTRL_RETRIES;
    for (;;) {
        int32_t rc = wasmos_ipc_send(g_fb_ep, g_vt_ep, (int32_t)type, 0, arg0, arg1, arg2, arg3);
        if (rc == 0) {
            return 0;
        }
        if (rc != IPC_ERR_FULL || ++tries >= max_tries) {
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
        /* FIXME: if client queues stay saturated, drop the reply so VT keeps
         * servicing input/output rather than blocking indefinitely. */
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

static void vt_store_cell(vt_tty_t* tty, uint16_t row, uint16_t col, uint32_t ch) {
    if (!tty || !tty->cells || row >= tty->rows || col >= tty->cols) {
        return;
    }
    uint32_t idx = vt_cell_index(tty, row, col);
    tty->cells[idx].ch = ch;
    tty->cells[idx].fg = tty->fg;
    tty->cells[idx].bg = tty->bg;
    tty->cells[idx].attr = tty->attr;
}

static uint16_t vt_clamp_row(const vt_tty_t* tty, int32_t row) {
    if (row < 0) {
        return 0;
    }
    if (row >= (int32_t)tty->rows) {
        return (uint16_t)(tty->rows - 1u);
    }
    return (uint16_t)row;
}

static uint16_t vt_clamp_col(const vt_tty_t* tty, int32_t col) {
    if (col < 0) {
        return 0;
    }
    if (col >= (int32_t)tty->cols) {
        return (uint16_t)(tty->cols - 1u);
    }
    return (uint16_t)col;
}

static void vt_csi_reset(vt_tty_t* tty) {
    if (!tty) {
        return;
    }
    tty->csi_count = 0;
    tty->csi_current = 0;
    tty->csi_have_current = 0;
    tty->csi_private = 0;
}

static void vt_csi_push_param(vt_tty_t* tty) {
    if (!tty) {
        return;
    }
    if (tty->csi_count >= sizeof(tty->csi_params) / sizeof(tty->csi_params[0])) {
        tty->csi_current = 0;
        tty->csi_have_current = 0;
        return;
    }
    tty->csi_params[tty->csi_count++] = tty->csi_current;
    tty->csi_current = 0;
    tty->csi_have_current = 0;
}

static uint16_t vt_csi_param(vt_tty_t* tty, uint8_t index, uint16_t def) {
    if (!tty) {
        return def;
    }
    if (index < tty->csi_count) {
        uint16_t v = tty->csi_params[index];
        return v == 0 ? def : v;
    }
    return def;
}

static void vt_clear_cell(vt_tty_t* tty, uint16_t row, uint16_t col, uint8_t render_now) {
    if (!tty || !tty->cells || row >= tty->rows || col >= tty->cols) {
        return;
    }
    vt_store_cell(tty, row, col, ' ');
    if (render_now) {
        vt_render_cell(tty, row, col);
    }
}

static void vt_apply_sgr(vt_tty_t* tty, uint16_t code) {
    if (!tty) {
        return;
    }
    if (code == 0) {
        tty->fg = 15;
        tty->bg = 0;
        tty->attr = 0;
        return;
    }
    if (code == 1) {
        tty->attr |= 0x01u;
        return;
    }
    if (code == 22) {
        tty->attr &= (uint8_t)~0x01u;
        return;
    }
    if (code >= 30 && code <= 37) {
        tty->fg = (uint8_t)(code - 30);
        return;
    }
    if (code >= 90 && code <= 97) {
        tty->fg = (uint8_t)(8 + (code - 90));
        return;
    }
    if (code == 39) {
        tty->fg = 15;
        return;
    }
    if (code >= 40 && code <= 47) {
        tty->bg = (uint8_t)(code - 40);
        return;
    }
    if (code >= 100 && code <= 107) {
        tty->bg = (uint8_t)(8 + (code - 100));
        return;
    }
    if (code == 49) {
        tty->bg = 0;
        return;
    }
}

static void vt_apply_private_csi(uint32_t tty_index, vt_tty_t* tty, uint8_t final) {
    if (!tty || (final != 'h' && final != 'l')) {
        return;
    }

    uint8_t has_cursor_param = 0;
    for (uint8_t i = 0; i < tty->csi_count; ++i) {
        if (tty->csi_params[i] == 25u) {
            has_cursor_param = 1u;
            break;
        }
    }
    if (!has_cursor_param) {
        return;
    }

    tty->cursor_visible = (final == 'h') ? 1u : 0u;
    if ((tty_index != 0u) && vt_render_live(tty_index) && tty->cursor_visible) {
        vt_fb_set_cursor(tty);
    }
}

static void vt_apply_csi(uint32_t tty_index, vt_tty_t* tty, uint8_t final) {
    if (!tty) {
        return;
    }
    uint8_t render_now = (tty_index != 0) && vt_render_live(tty_index);
    switch (final) {
    case 'A': {
        uint16_t n = vt_csi_param(tty, 0, 1);
        tty->cursor_row = vt_clamp_row(tty, (int32_t)tty->cursor_row - (int32_t)n);
        break;
    }
    case 'B': {
        uint16_t n = vt_csi_param(tty, 0, 1);
        tty->cursor_row = vt_clamp_row(tty, (int32_t)tty->cursor_row + (int32_t)n);
        break;
    }
    case 'C': {
        uint16_t n = vt_csi_param(tty, 0, 1);
        tty->cursor_col = vt_clamp_col(tty, (int32_t)tty->cursor_col + (int32_t)n);
        break;
    }
    case 'D': {
        uint16_t n = vt_csi_param(tty, 0, 1);
        tty->cursor_col = vt_clamp_col(tty, (int32_t)tty->cursor_col - (int32_t)n);
        break;
    }
    case 'H':
    case 'f': {
        uint16_t row = vt_csi_param(tty, 0, 1);
        uint16_t col = vt_csi_param(tty, 1, 1);
        tty->cursor_row = vt_clamp_row(tty, (int32_t)row - 1);
        tty->cursor_col = vt_clamp_col(tty, (int32_t)col - 1);
        break;
    }
    case 'J': {
        uint16_t mode = (tty->csi_count > 0) ? tty->csi_params[0] : 0;
        if (mode == 2) {
            for (uint16_t r = 0; r < tty->rows; ++r) {
                for (uint16_t c = 0; c < tty->cols; ++c) {
                    vt_clear_cell(tty, r, c, render_now);
                }
            }
        } else if (mode == 1) {
            for (uint16_t r = 0; r <= tty->cursor_row; ++r) {
                uint16_t max_col =
                    (r == tty->cursor_row) ? tty->cursor_col : (uint16_t)(tty->cols - 1u);
                for (uint16_t c = 0; c <= max_col; ++c) {
                    vt_clear_cell(tty, r, c, render_now);
                }
            }
        } else {
            for (uint16_t r = tty->cursor_row; r < tty->rows; ++r) {
                uint16_t start_col = (r == tty->cursor_row) ? tty->cursor_col : 0;
                for (uint16_t c = start_col; c < tty->cols; ++c) {
                    vt_clear_cell(tty, r, c, render_now);
                }
            }
        }
        break;
    }
    case 'K': {
        uint16_t mode = (tty->csi_count > 0) ? tty->csi_params[0] : 0;
        if (mode == 2) {
            for (uint16_t c = 0; c < tty->cols; ++c) {
                vt_clear_cell(tty, tty->cursor_row, c, render_now);
            }
        } else if (mode == 1) {
            for (uint16_t c = 0; c <= tty->cursor_col; ++c) {
                vt_clear_cell(tty, tty->cursor_row, c, render_now);
            }
        } else {
            for (uint16_t c = tty->cursor_col; c < tty->cols; ++c) {
                vt_clear_cell(tty, tty->cursor_row, c, render_now);
            }
        }
        break;
    }
    case 'm': {
        if (tty->csi_count == 0) {
            vt_apply_sgr(tty, 0);
            break;
        }
        for (uint8_t i = 0; i < tty->csi_count; ++i) {
            vt_apply_sgr(tty, tty->csi_params[i]);
        }
        break;
    }
    case 's':
        tty->cursor_saved_row = tty->cursor_row;
        tty->cursor_saved_col = tty->cursor_col;
        tty->cursor_saved_valid = 1u;
        break;
    case 'u':
        if (tty->cursor_saved_valid) {
            tty->cursor_row = tty->cursor_saved_row;
            tty->cursor_col = tty->cursor_saved_col;
        }
        break;
    default:
        break;
    }

    if (render_now) {
        vt_fb_set_cursor(tty);
    }
}

static void vt_render_cell(const vt_tty_t* tty, uint16_t row, uint16_t col) {
    if (!tty || !tty->cells || row >= tty->rows || col >= tty->cols) {
        return;
    }
    uint32_t idx = vt_cell_index(tty, row, col);
    const vt_cell_t* cell = &tty->cells[idx];
    uint32_t packed = vt_pack_cell_colors(cell);
    (void)vt_fb_send(
        FBTEXT_IPC_CELL_WRITE_REQ, (int32_t)col, (int32_t)row, (int32_t)cell->ch, (int32_t)packed);
}

static int32_t vt_render_cell_switch(const vt_tty_t* tty, uint16_t row, uint16_t col) {
    if (!tty || !tty->cells || row >= tty->rows || col >= tty->cols) {
        return -1;
    }
    uint32_t idx = vt_cell_index(tty, row, col);
    const vt_cell_t* cell = &tty->cells[idx];
    uint32_t packed = vt_pack_cell_colors(cell);
    return vt_fb_send_switch(
        FBTEXT_IPC_CELL_WRITE_REQ, (int32_t)col, (int32_t)row, (int32_t)cell->ch, (int32_t)packed);
}

static void vt_scroll_up(vt_tty_t* tty, uint8_t render_now) {
    if (!tty || !tty->cells) {
        return;
    }
    /* The top row leaves the screen; a pseudo slot keeps it for its master's
     * view. A line the history has no memory for is lost, as it was before
     * there was a history. */
    if (tty->history) {
        (void)vt_history_push(tty->history, tty->cells, tty->cols);
    }

    for (uint16_t row = 1; row < tty->rows; ++row) {
        for (uint16_t col = 0; col < tty->cols; ++col) {
            uint32_t dst = vt_cell_index(tty, (uint16_t)(row - 1u), col);
            uint32_t src = vt_cell_index(tty, row, col);
            tty->cells[dst] = tty->cells[src];
        }
    }
    for (uint16_t col = 0; col < tty->cols; ++col) {
        uint32_t idx = vt_cell_index(tty, (uint16_t)(tty->rows - 1u), col);
        tty->cells[idx].ch = ' ';
        tty->cells[idx].fg = tty->fg;
        tty->cells[idx].bg = tty->bg;
        tty->cells[idx].attr = tty->attr;
    }

    if (render_now) {
        (void)vt_fb_send(FBTEXT_IPC_SCROLL_REQ, 1, 0, 0, 0);
    }
}

static void vt_put_char_tty0(vt_tty_t* tty, uint8_t ch) {
    char c = (char)ch;
    if (tty) {
        if (c == '\r') {
            tty->cursor_col = 0;
        } else if (c == '\n') {
            tty->cursor_col = 0;
            if (tty->cursor_row + 1u >= tty->rows) {
                vt_scroll_up(tty, 0);
                tty->cursor_row = (uint16_t)(tty->rows - 1u);
            } else {
                tty->cursor_row++;
            }
        } else if (c == '\b') {
            if (tty->cursor_col > 0) {
                tty->cursor_col--;
            }
            vt_store_cell(tty, tty->cursor_row, tty->cursor_col, ' ');
        } else {
            vt_store_cell(tty, tty->cursor_row, tty->cursor_col, (uint32_t)c);
            tty->cursor_col++;
            if (tty->cursor_col >= tty->cols) {
                tty->cursor_col = 0;
                if (tty->cursor_row + 1u >= tty->rows) {
                    vt_scroll_up(tty, 0);
                    tty->cursor_row = (uint16_t)(tty->rows - 1u);
                } else {
                    tty->cursor_row++;
                }
            }
        }
    }
    (void)wasmos_console_write(addr_cast(int32_t, &c), 1);
}

static void vt_put_char_virtual(vt_tty_t* tty, uint32_t tty_index, uint8_t ch) {
    if (!tty) {
        return;
    }
    uint8_t render_now = vt_render_live(tty_index);

    if (ch == '\r') {
        tty->cursor_col = 0;
        if (render_now) {
            vt_fb_set_cursor(tty);
        }
        return;
    }
    if (ch == '\n') {
        tty->cursor_col = 0;
        if (tty->cursor_row + 1u >= tty->rows) {
            vt_scroll_up(tty, render_now);
            tty->cursor_row = (uint16_t)(tty->rows - 1u);
        } else {
            tty->cursor_row++;
        }
        if (render_now) {
            vt_fb_set_cursor(tty);
        }
        return;
    }
    if (ch == '\b') {
        if (tty->cursor_col > 0) {
            tty->cursor_col--;
        }
        vt_store_cell(tty, tty->cursor_row, tty->cursor_col, ' ');
        if (render_now) {
            vt_render_cell(tty, tty->cursor_row, tty->cursor_col);
            vt_fb_set_cursor(tty);
        }
        return;
    }
    if (ch == '\t') {
        uint16_t next = (uint16_t)((tty->cursor_col + 8u) & ~7u);
        while (tty->cursor_col < next) {
            vt_put_char_virtual(tty, tty_index, ' ');
        }
        return;
    }

    vt_store_cell(tty, tty->cursor_row, tty->cursor_col, (uint32_t)ch);
    if (render_now) {
        vt_render_cell(tty, tty->cursor_row, tty->cursor_col);
    }

    tty->cursor_col++;
    if (tty->cursor_col >= tty->cols) {
        tty->cursor_col = 0;
        if (tty->cursor_row + 1u >= tty->rows) {
            vt_scroll_up(tty, render_now);
            tty->cursor_row = (uint16_t)(tty->rows - 1u);
        } else {
            tty->cursor_row++;
        }
    }
    if (render_now) {
        vt_fb_set_cursor(tty);
    }
}

static void vt_draw_tty0_hint(void) {
    vt_tty_t* tty = vt_tty_of(0);
    if (!tty) {
        return;
    }
    tty->fg = 14;
    tty->bg = 0;
    tty->attr = 0;
    tty->cursor_row = 0;
    tty->cursor_col = 0;
    const char* line0 = "tty0 system console (read-only)";
    const char* line1 = "press F2/F3/F4 or Ctrl+Shift+F2/F3/F4";
    while (*line0) {
        vt_put_char_virtual(tty, 0, (uint8_t)*line0++);
    }
    vt_put_char_virtual(tty, 0, (uint8_t)'\n');
    while (*line1) {
        vt_put_char_virtual(tty, 0, (uint8_t)*line1++);
    }
    vt_put_char_virtual(tty, 0, (uint8_t)'\n');
    tty->fg = 15;
}

static void vt_process_byte(uint32_t tty_index, vt_tty_t* tty, uint8_t c) {
    if (!tty) {
        return;
    }
    switch (tty->esc) {
    case ESC_NORMAL:
        if (c == 0x1B) {
            tty->esc = ESC_ESC;
        } else if (tty_index == 0) {
            vt_put_char_tty0(tty, c);
        } else {
            vt_put_char_virtual(tty, tty_index, c);
        }
        break;
    case ESC_ESC:
        if (c == '[') {
            tty->esc = ESC_CSI;
            vt_csi_reset(tty);
        } else {
            tty->esc = ESC_NORMAL;
        }
        break;
    case ESC_CSI:
        if (c == '?') {
            tty->csi_private = 1;
            break;
        }
        if (c >= '0' && c <= '9') {
            uint32_t next = (uint32_t)tty->csi_current * 10u + (uint32_t)(c - '0');
            tty->csi_current = next > 0xFFFFu ? 0xFFFFu : (uint16_t)next;
            tty->csi_have_current = 1;
            break;
        }
        if (c == ';') {
            vt_csi_push_param(tty);
            break;
        }
        if (c >= 0x40 && c <= 0x7E) {
            if (tty->csi_have_current || tty->csi_count > 0) {
                vt_csi_push_param(tty);
            }
            if (tty->csi_private) {
                vt_apply_private_csi(tty_index, tty, c);
            } else {
                vt_apply_csi(tty_index, tty, c);
            }
            tty->esc = ESC_NORMAL;
            vt_csi_reset(tty);
        }
        break;
    }
}

static void vt_serial_flush(void) {
    if (g_serial_out_len == 0) {
        return;
    }
    (void)wasmos_serial_owner_write(addr_cast(int32_t, g_serial_out), (int32_t)g_serial_out_len);
    g_serial_out_len = 0;
}

/* Sink of a slot's merged output stream (vt_outmux.h): every byte is rendered
 * into the slot, and the serial-bound slot's bytes are also queued for serial.
 * Serial is mirrored only once the console ring is registered, because until
 * then the kernel still transmits console output itself. */
static void vt_slot_sink(void* user, uint8_t byte) {
    vt_slot_t* slot = (vt_slot_t*)user;
    vt_process_byte(slot->number, &slot->tty, byte);
    if (slot->kind == VT_SLOT_PSEUDO && vt_slot_pty_touch(slot)) {
        /* One edge per fetch (vt_slot_pty_touch); one the master's queue
         * refuses is asked for again by the next byte. */
        if (wasmos_ipc_send(
                slot->pty_master_ep, g_vt_ep, VT_PTY_DIRTY, 0, (int32_t)slot->number, 0, 0, 0) !=
            0) {
            vt_slot_pty_dirty_lost(slot);
        }
    }
    if (slot->number == g_serial_tty && g_klog_ring_ready) {
        g_serial_out[g_serial_out_len++] = byte;
        if (g_serial_out_len == (uint32_t)sizeof(g_serial_out)) {
            vt_serial_flush();
        }
    }
}

/* Writer output for a text slot: a console write of a process on that slot, or
 * the VT's own echo of typed input. */
static void vt_slot_write(uint32_t number, const uint8_t* bytes, uint32_t len) {
    vt_slot_t* slot = number == 0 ? 0 : vt_slots_get(&g_slots, number);
    if (!slot) {
        return;
    }
    vt_outmux_set_cols(&slot->outmux, slot->tty.cols);
    vt_outmux_write(&slot->outmux, bytes, len, vt_slot_sink, slot);
}

/* A cell that matches the framebuffer's cleared state (a blank space on the
 * default background) does not need replaying after an FBTEXT_IPC_CLEAR_REQ.
 * Skipping these collapses the per-cell replay of a mostly-empty slot (e.g. a
 * CLI with a prompt) from rows*cols cell writes to just the non-blank ones;
 * replaying a full grid into the framebuffer's depth-limited queue otherwise
 * spins vt_fb_send_switch's per-cell retry for tens of seconds. */
static int vt_cell_is_blank(const vt_cell_t* cell) {
    return (cell->ch == (uint32_t)' ' || cell->ch == 0u) && cell->bg == 0u;
}

/* Repaint tty_index onto the framebuffer.  With the shared blit grid attached
 * this is a single FBTEXT_IPC_BLIT_GRID_REQ for the whole grid; otherwise it
 * falls back to per-cell writes that skip already-blank cells.  reliable=1 (the
 * tty-switch path) sends through vt_fb_send_switch, which retries up to
 * VT_FB_SWITCH_CELL_RETRIES and yields between rows; reliable=0 uses the plain
 * best-effort send.  Cells dropped under sustained backpressure are tolerated in
 * both paths.  Returns 0, or -1 for an invalid slot or an unallocated grid. */
static int32_t vt_replay_tty(uint32_t tty_index, uint8_t reliable) {
    vt_tty_t* tty = vt_tty_of(tty_index);
    if (!tty || !tty->cells) {
        return -1;
    }

    /* Fast path: copy the whole grid into the shared blit buffer and repaint it
     * with a single IPC.  No per-cell loop, no yield, no queue storm. */
    if (g_blit_ready && g_blit_grid) {
        uint32_t cells = (uint32_t)tty->rows * (uint32_t)tty->cols;
        if (cells > VT_BLIT_MAX_CELLS) {
            cells = VT_BLIT_MAX_CELLS;
        }
        memcpy(g_blit_grid, tty->cells, cells * (uint32_t)sizeof(fbtext_blit_cell_t));
        (void)vt_fb_send_switch(
            FBTEXT_IPC_BLIT_GRID_REQ, (int32_t)tty->cols, (int32_t)tty->rows, 0, 0);
        vt_fb_set_cursor(tty);
        return 0;
    }

    uint32_t dropped_cells = 0;

    for (uint16_t row = 0; row < tty->rows; ++row) {
        for (uint16_t col = 0; col < tty->cols; ++col) {
            /* The framebuffer was just cleared to blanks; only paint the cells
             * that differ from that cleared state. */
            if (vt_cell_is_blank(&tty->cells[vt_cell_index(tty, row, col)])) {
                continue;
            }
            if (reliable) {
                if (vt_render_cell_switch(tty, row, col) != 0) {
                    dropped_cells++;
                }
            } else {
                vt_render_cell(tty, row, col);
            }
        }
        if (reliable) {
            /* Give the framebuffer service an explicit scheduling window
             * between replay rows to reduce queue saturation bursts. */
            (void)wasmos_sched_yield();
        }
    }

    /* FIXME: replay currently remains best-effort under sustained framebuffer
     * backpressure; dropped cell updates are tolerated to avoid switch abort
     * loops and user-visible tty switch failures during stress. */
    (void)dropped_cells;
    vt_fb_set_cursor(tty);
    return 0;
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
     * owned the framebuffer), so unlock it BEFORE the clear/replay below.  The
     * framebuffer driver does not service cell writes while the overlay is
     * locked, so replaying ~rows*cols cells into a locked surface backs up its
     * IPC queue and spins vt_fb_send_switch's per-cell retry (up to
     * VT_FB_SWITCH_CELL_RETRIES) — an ~80 s wedge that looks like a hang. */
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
    if (vt_replay_tty(tty_index, 1) != 0) {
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

/* Active keyboard keymap (single decoder for the whole system).  Three layers,
 * indexed by PS/2 set-1 scancode 0..57.  Built-in default is US QWERTY (AltGr
 * layer all zero); vt_load_keymap() replaces it at init with a layout loaded
 * from /boot/system/keymaps, falling back to this built-in on any failure. */
static uint8_t g_km_plain[58] = {0,   0x1B, '1',  '2',  '3',  '4', '5', '6',  '7', '8', '9', '0',
                                 '-', '=',  '\b', '\t', 'q',  'w', 'e', 'r',  't', 'y', 'u', 'i',
                                 'o', 'p',  '[',  ']',  '\n', 0,   'a', 's',  'd', 'f', 'g', 'h',
                                 'j', 'k',  'l',  ';',  '\'', '`', 0,   '\\', 'z', 'x', 'c', 'v',
                                 'b', 'n',  'm',  ',',  '.',  '/', 0,   '*',  0,   ' '};

static uint8_t g_km_shift[58] = {0,   0x1B, '!',  '@',  '#',  '$', '%', '^', '&', '*', '(', ')',
                                 '_', '+',  '\b', '\t', 'Q',  'W', 'E', 'R', 'T', 'Y', 'U', 'I',
                                 'O', 'P',  '{',  '}',  '\n', 0,   'A', 'S', 'D', 'F', 'G', 'H',
                                 'J', 'K',  'L',  ':',  '"',  '~', 0,   '|', 'Z', 'X', 'C', 'V',
                                 'B', 'N',  'M',  '<',  '>',  '?', 0,   '*', 0,   ' '};

static uint8_t g_km_altgr[58] = {0};

/* scancode -> character using the active keymap and modifier state.  AltGr wins
 * when its layer has a glyph for the key; otherwise Shift/plain.  Matches the
 * compositor's scancode_to_ascii precedence. */
static uint8_t vt_keymap_decode(uint32_t sc) {
    if (sc >= 58u) {
        return 0;
    }
    if (g_altgr_down && g_km_altgr[sc] != 0) {
        return g_km_altgr[sc];
    }
    return g_shift_down ? g_km_shift[sc] : g_km_plain[sc];
}

/* Parse one "0xNN" token starting at *p (skipping leading spaces/tabs). */
static int vt_parse_hex(const char** p, const char* end, uint32_t* out) {
    const char* q = *p;
    while (q < end && (*q == ' ' || *q == '\t')) {
        q++;
    }
    if (q + 2 > end || q[0] != '0' || (q[1] != 'x' && q[1] != 'X')) {
        return -1;
    }
    q += 2;
    uint32_t v = 0;
    int digits = 0;
    while (q < end) {
        char c = *q;
        int d;
        if (c >= '0' && c <= '9') {
            d = c - '0';
        } else if (c >= 'a' && c <= 'f') {
            d = c - 'a' + 10;
        } else if (c >= 'A' && c <= 'F') {
            d = c - 'A' + 10;
        } else {
            break;
        }
        v = v * 16u + (uint32_t)d;
        digits++;
        q++;
    }
    if (digits == 0) {
        return -1;
    }
    *p = q;
    *out = v;
    return 0;
}

/* Parse a .kmap file (rows "<scancode> <plain> <shift> <altgr>" in hex) into the
 * active keymap.  Comment (#), blank, and non-data lines (e.g. "name ...") are
 * skipped.  Returns the number of scancode rows applied. */
static int vt_parse_keymap(const char* data, uint32_t len) {
    const char* p = data;
    const char* end = data + len;
    int rows = 0;
    while (p < end) {
        while (p < end && (*p == ' ' || *p == '\t')) {
            p++;
        }
        if (p < end && (*p == '#' || *p == '\n' || *p == '\r')) {
            while (p < end && *p != '\n') {
                p++;
            }
            if (p < end) {
                p++;
            }
            continue;
        }
        const char* save = p;
        uint32_t sc, pl, sh, ag;
        if (vt_parse_hex(&p, end, &sc) == 0 && vt_parse_hex(&p, end, &pl) == 0 &&
            vt_parse_hex(&p, end, &sh) == 0 && vt_parse_hex(&p, end, &ag) == 0 && sc < 58u) {
            g_km_plain[sc] = (uint8_t)pl;
            g_km_shift[sc] = (uint8_t)sh;
            g_km_altgr[sc] = (uint8_t)ag;
            rows++;
        } else {
            p = save;
        }
        while (p < end && *p != '\n') {
            p++;
        }
        if (p < end) {
            p++;
        }
    }
    return rows;
}

/* The active layout, read from the filesystem once fs.vfs is first reported.
 * Until then, and for good if the read fails, the built-in US layout decodes, so
 * keyboard input always works. The build names the file (Kconfig "Keyboard
 * layout", src/services/vt/BUILD.py). */
#ifndef VT_KEYMAP_PATH
#define VT_KEYMAP_PATH "/boot/system/keymaps/us-qwerty.kmap"
#endif
#define VT_KEYMAP_MAX 4096u

/* Keymap read state: the transfer buffer the filesystem writes the file into,
 * held from the request until its reply, and whether a read has been started
 * (the layout is loaded once; a restarted filesystem does not reload it). */
static int32_t g_keymap_bid = -1;
static int32_t g_keymap_req = 0; /* the read's intent id while it is in flight */
static uint8_t g_keymap_started = 0;

static void vt_keymap_read_done(void* user, const wasmos_ipc_message_t* msg) {
    static char km_buf[VT_KEYMAP_MAX];
    int32_t total = msg->type == FS_IPC_RESP ? msg->arg0 : -1;
    (void)user;
    if (total <= 0 || (uint32_t)total > sizeof(km_buf) ||
        wasmos_xfer_buffer_read(g_keymap_bid, km_buf, total, 0) != 0) {
        printf("[vt] keymap load failed (%s); using built-in US\n", VT_KEYMAP_PATH);
    } else {
        int rows = vt_parse_keymap(km_buf, (uint32_t)total);
        printf("[vt] keymap loaded: %s (%d rows)\n", VT_KEYMAP_PATH, rows);
    }
    (void)wasmos_xfer_buffer_release(g_keymap_bid);
    g_keymap_bid = -1;
    g_keymap_req = 0;
}

/* The filesystem ended with the read in flight: drop it, and read again from
 * the next filesystem the watch reports. */
static void vt_keymap_read_abandon(void) {
    if (g_keymap_bid < 0) {
        return;
    }
    wasmos_sys_intent_cancel(&g_loop, g_keymap_req);
    (void)wasmos_xfer_buffer_release(g_keymap_bid);
    g_keymap_bid = -1;
    g_keymap_req = 0;
    g_keymap_started = 0;
}

/* Start reading the layout file through the filesystem: the vt owns the buffer
 * (path at offset 0) and grants the filesystem read+write; the filesystem writes
 * the contents back and replies. Releasing the buffer on the reply revokes the
 * grant. */
static void vt_keymap_read_start(void) {
    static const char path[] = VT_KEYMAP_PATH;
    uint32_t plen = (uint32_t)sizeof(path) - 1u;
    int32_t grant;

    if (g_keymap_started || g_fs_ep < 0) {
        return;
    }
    g_keymap_started = 1;
    g_keymap_bid = wasmos_xfer_buffer_acquire((int32_t)VT_KEYMAP_MAX);
    if (g_keymap_bid < 0) {
        g_keymap_bid = -1;
        printf("[vt] keymap load failed (%s); using built-in US\n", VT_KEYMAP_PATH);
        return;
    }
    /* TODO(#1062): this request goes to fs-manager as plain IPC, which fs-manager
     * serves only up to its client cap and refuses with WASMOS_FULL when its
     * queue is full; it moves to the fs channel (the libsys fs layer) in PR 4. */
    grant = wasmos_xfer_buffer_borrow(
        g_fs_ep, g_keymap_bid, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE);
    if (wasmos_xfer_buffer_write(g_keymap_bid, path, (int32_t)plen, 0) != 0 || grant < 0 ||
        wasmos_sys_intent_send(&g_loop,
                               g_fs_ep,
                               g_vt_ep,
                               FS_IPC_READ_PATH_REQ,
                               (int32_t)plen,
                               0,
                               g_keymap_bid,
                               grant,
                               vt_keymap_read_done,
                               0,
                               &g_keymap_req) != 0) {
        (void)wasmos_xfer_buffer_release(g_keymap_bid);
        g_keymap_bid = -1;
        printf("[vt] keymap load failed (%s); using built-in US\n", VT_KEYMAP_PATH);
    }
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

static int vt_input_q_push(vt_tty_t* tty, uint8_t ch) {
    return vt_ldisc_push(&g_ldisc, tty, ch);
}

static void vt_input_q_push_escape(vt_tty_t* tty, uint8_t final) {
    (void)vt_input_q_push(tty, 0x1B); /* ESC */
    (void)vt_input_q_push(tty, '[');
    (void)vt_input_q_push(tty, final);
}

static void vt_input_handle_char(uint32_t tty_index, uint8_t ch) {
    vt_ldisc_input(&g_ldisc, vt_tty_of(tty_index), ch);
}

/* Forward a decoded key event to the compositor (the vt-0 key sink), which maps
 * it to a GFX_EVENT_KEY for the focused window.  The vt is the single decoder,
 * so the message carries the decoded character plus the raw scancode and
 * modifier state.
 * arg0=ascii(keysym, 0 if none), arg1=scancode, arg2=flags
 * (bit0=down, bit1=extended, bit2=shift, bit3=ctrl, bit4=altgr). */
static void vt_forward_key_to_compositor(int32_t scancode, int32_t keyup, int32_t extended) {
    int32_t sink = vt_gfx_sink();
    if (sink < 0) {
        return; /* compositor has not claimed vt-0 yet */
    }
    uint8_t ascii =
        (!extended && scancode > 0 && scancode < 58) ? vt_keymap_decode((uint32_t)scancode) : 0;
    int32_t flags = (keyup == 0 ? 1 : 0) | (extended ? 2 : 0) | (g_shift_down ? 4 : 0) |
                    (g_ctrl_down ? 8 : 0) | (g_altgr_down ? 16 : 0);
    (void)wasmos_ipc_send(sink, g_vt_ep, VT_IPC_KEY_FORWARD, 0, (int32_t)ascii, scancode, flags, 0);
}

static void vt_handle_key_notify(int32_t scancode, int32_t keyup, int32_t extended) {
    /* Modifiers update the vt's own state and produce no text. On vt-0 they are
     * still forwarded, press and release, so a gfx app can bind a modifier as a
     * key of its own (a game's fire or run key); the flags word of every other
     * key carries the same state for apps that only need chords. */
    int modifier = 0;
    if (scancode == 0x1D) { /* Ctrl (left + extended right) */
        g_ctrl_down = keyup ? 0 : 1;
        modifier = 1;
    } else if (scancode == 0x2A || scancode == 0x36) { /* Left/Right Shift */
        g_shift_down = keyup ? 0 : 1;
        modifier = 1;
    } else if (scancode == 0x38 && extended) { /* AltGr (right Alt) */
        g_altgr_down = keyup ? 0 : 1;
        modifier = 1;
    }
    if (modifier) {
        if (g_active_tty == 0) {
            vt_forward_key_to_compositor(scancode, keyup, extended);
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
            if (g_ctrl_down && g_shift_down && scancode >= 0x3B &&
                scancode <= 0x3E) { /* Ctrl+Shift+F1..F4 => tty0..tty3 */
                (void)vt_switch_tty((uint32_t)(scancode - 0x3B));
                return;
            }
        }
        vt_forward_key_to_compositor(scancode, keyup, extended);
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
            return;
        }

        if (scancode == 0x48) { /* Up */
            vt_input_q_push_escape(tty, 'A');
            return;
        } else if (scancode == 0x50) { /* Down */
            vt_input_q_push_escape(tty, 'B');
            return;
        } else if (scancode == 0x4D) { /* Right */
            vt_input_q_push_escape(tty, 'C');
            return;
        } else if (scancode == 0x4B) { /* Left */
            vt_input_q_push_escape(tty, 'D');
            return;
        } else if (scancode == 0x47) { /* Home */
            (void)vt_input_q_push(tty, 0x1B);
            (void)vt_input_q_push(tty, '[');
            (void)vt_input_q_push(tty, 'H');
            return;
        } else if (scancode == 0x4F) { /* End */
            (void)vt_input_q_push(tty, 0x1B);
            (void)vt_input_q_push(tty, '[');
            (void)vt_input_q_push(tty, 'F');
            return;
        } else if (scancode == 0x49) { /* Page Up */
            (void)vt_input_q_push(tty, 0x1B);
            (void)vt_input_q_push(tty, '[');
            (void)vt_input_q_push(tty, '5');
            (void)vt_input_q_push(tty, '~');
            return;
        } else if (scancode == 0x51) { /* Page Down */
            (void)vt_input_q_push(tty, 0x1B);
            (void)vt_input_q_push(tty, '[');
            (void)vt_input_q_push(tty, '6');
            (void)vt_input_q_push(tty, '~');
            return;
        } else if (scancode == 0x52) { /* Insert */
            (void)vt_input_q_push(tty, 0x1B);
            (void)vt_input_q_push(tty, '[');
            (void)vt_input_q_push(tty, '2');
            (void)vt_input_q_push(tty, '~');
            return;
        } else if (scancode == 0x53) { /* Delete */
            (void)vt_input_q_push(tty, 0x1B);
            (void)vt_input_q_push(tty, '[');
            (void)vt_input_q_push(tty, '3');
            (void)vt_input_q_push(tty, '~');
            return;
        }
    }

    if (g_ctrl_down && g_shift_down) {
        /* Set 1 scancodes: F1..F4 => 0x3B..0x3E map to tty0..tty3. */
        if (scancode >= 0x3B && scancode <= 0x3E) {
            (void)vt_switch_tty((uint32_t)(scancode - 0x3B));
            return;
        }
    }

    uint8_t ch = 0;
    if (g_ctrl_down) {
        /* Minimal cooked-mode control set for line discipline. */
        if (scancode == 0x16) {        /* U */
            ch = 0x15;                 /* NAK / Ctrl+U */
        } else if (scancode == 0x2E) { /* C */
            ch = 0x03;                 /* ETX / Ctrl+C */
        } else if (scancode == 0x19) { /* P */
            ch = 0x10;                 /* DLE / Ctrl+P */
        } else if (scancode == 0x31) { /* N */
            ch = 0x0E;                 /* SO / Ctrl+N */
        }
    }
    if (ch == 0) {
        if (scancode <= 0 || scancode >= 58) {
            return;
        }
        ch = vt_keymap_decode((uint32_t)scancode);
    }
    if (ch == 0) {
        return;
    }
    /* tty0 is the system console mirror; CLI sessions are tty1+. */
    if (g_active_tty == 0) {
        return;
    }
    vt_input_handle_char(g_active_tty, ch);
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
 * (vt_outmux.h).  Kernel log never targets vt-0, whose byte path calls
 * wasmos_console_write and would loop back into the ring; a record naming a slot
 * the VT does not have is shown as kernel log rather than dropped.
 *
 * Rendering is deferred for the whole drain and the visible slot, if it received
 * anything, is closed with one full-grid blit.  Per-cell rendering would issue
 * one framebuffer IPC per character, and the ring delivers bursts of whole lines
 * -- thousands of cells during boot -- which is the same queue-flooding shape
 * that wedged tty switches before the blit path existed.  The grid is
 * authoritative, so a batch repaint loses nothing. */
static void vt_drain_klog_ring(void) {
    if (!g_klog_ring_ready) {
        return;
    }
    /* Zeroed once per drain: every record read fills what it reports, and the
     * analyzer cannot see through the ring read to know that. */
    uint8_t record[VT_CONSOLE_RECORD_MAX] = {0};
    uint8_t active_touched = 0;
    uint32_t consumed = 0;
    uint32_t consumed_bytes = 0;
    g_render_defer = 1;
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
            }
            active_touched |= (uint8_t)(g_active_tty == VT_KLOG_TTY);
        } else {
            vt_slot_write(slot, text, text_len);
            active_touched |= (uint8_t)(g_active_tty == slot);
        }
    }
    g_render_defer = 0;
    /* The read index has moved past every record taken above, so a writer the
     * kernel parked on a full ring (console_write) now finds room. Told before
     * the repaint, so the writer runs while this slot is redrawn. */
    if (consumed) {
        (void)wasmos_console_ring_consumed();
    }
    if (active_touched && !g_switch_barrier) {
        (void)vt_replay_tty(g_active_tty, 0);
    }
}

/* Set up the shared cell-grid blit buffer: acquire an xfer-buffer, map it into
 * the VT's linear memory (write side), grant the framebuffer driver READ
 * access, and hand it the buffer/borrow ids so it can map and render from it.
 * Best-effort: on failure g_blit_ready stays 0 and vt_replay_tty falls back to
 * per-cell writes. */
static void vt_blit_release(void) {
    g_blit_ready = 0;
    g_blit_grid = 0;
    if (g_blit_bid >= 0) {
        /* Releasing revokes the grant the previous framebuffer held. */
        (void)wasmos_xfer_buffer_release(g_blit_bid);
        g_blit_bid = -1;
    }
}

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
    if (grant < 0 || vt_fb_send_switch(FBTEXT_IPC_BLIT_ATTACH_REQ,
                                       g_blit_bid,
                                       grant,
                                       (int32_t)g_vt_cols,
                                       (int32_t)g_vt_rows) != 0) {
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
#define VT_CLI_PATH "/boot/system/services/cli.wap"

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
 * re-laid out. vt-0 belongs to the compositor and is never repainted here. */
static void vt_fb_repaint(void) {
    if (g_fb_ep < 0 || g_active_tty == 0u) {
        return;
    }
    if (vt_fb_send_switch(FBTEXT_IPC_CLEAR_REQ, 0, 0, 0, 0) == 0) {
        (void)vt_replay_tty(g_active_tty, 1);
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
static int32_t g_geometry_req = 0; /* the query's intent id while it is in flight */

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
    vt_keymap_read_start();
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
        vt_keymap_read_abandon();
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

/* ------------------------------------------------------------- /dev/tty */

/* devices/char/tty is the vt's one node, and a STREAM: nothing renders. */
static int32_t vt_tty_on_render(void* user, uint64_t token, char* out, uint32_t cap) {
    (void)user;
    (void)token;
    (void)out;
    (void)cap;
    return WASMOS_ERR_SYSFS_NODE_GONE;
}

/* A sysfs appeared (or asked for the tree again): register the node. A
 * descriptor a sysfs other than this one opened went with that sysfs. */
static void vt_tty_on_replay(void* user, wasmos_sys_sysfs_owner_t* owner) {
    (void)user;
    (void)vt_ttydev_forget_others(&g_ttydevs, owner->sysfs_endpoint);
    if (wasmos_sys_sysfs_owner_add(
            owner, 0, VT_TTY_TOKEN, SYSFS_NODE_STREAM, "devices/char/tty", 0) != 0) {
        printf("[vt] cannot queue /sys/devices/char/tty\n");
    }
}

static void vt_tty_on_refused(void* user, int32_t status, int32_t index) {
    (void)user;
    (void)index;
    printf("[vt] sysfs refused /sys/devices/char/tty: %d\n", (int)status);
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
 * drain renders, the grid repainted once afterwards rather than cell by cell. */
static void vt_tty_write(vt_ttydev_t* dev, const wasmos_sys_sysfs_stream_t* req) {
    uint8_t chunk[128];
    uint32_t done = 0;
    int32_t code = 0;
    if (dev->hung_up) {
        (void)vt_tty_answer(req, WASMOS_ERR_VT_TTY_HUNG_UP, 0);
        return;
    }
    vt_drain_klog_ring();
    g_render_defer = 1;
    while (done < req->len) {
        uint32_t n = req->len - done < sizeof(chunk) ? req->len - done : (uint32_t)sizeof(chunk);
        if (wasmos_xfer_buffer_read(req->data_buffer, chunk, (int32_t)n, (int32_t)done) != 0) {
            code = done > 0u ? 0 : WASMOS_ERR_FS_BUFFER;
            break;
        }
        vt_slot_write(dev->slot, chunk, n);
        done += n;
    }
    g_render_defer = 0;
    if (done > 0u && dev->slot == g_active_tty && !g_switch_barrier) {
        (void)vt_replay_tty(g_active_tty, 0);
    }
    (void)vt_tty_answer(req, code, done);
}

static void vt_tty_on_stream(void* user, const wasmos_sys_sysfs_stream_t* req) {
    (void)user;
    if (req->token != VT_TTY_TOKEN) {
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

/* Start serving /dev/tty. A failure leaves /sys/devices/char/tty absent and
 * the terminal itself unaffected. */
static void vt_tty_init(int32_t proc_endpoint) {
    g_sysfs_ep = wasmos_ipc_create_endpoint();
    if (g_sysfs_ep < 0) {
        printf("[vt] /dev/tty endpoint create failed; /dev/tty stays absent\n");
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
        printf("[vt] sysfs owner init failed; /dev/tty stays absent\n");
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

/* The vt reads and writes a master's buffers as a grantee. */
static int vt_xfer_read(void* user, int32_t buffer, void* dst, uint32_t len, int32_t offset) {
    (void)user;
    return wasmos_xfer_buffer_read(buffer, dst, (int32_t)len, offset);
}

static int vt_xfer_write(void* user, int32_t buffer, const void* src, uint32_t len,
                         int32_t offset) {
    (void)user;
    return wasmos_xfer_buffer_write(buffer, src, (int32_t)len, offset);
}

static int vt_xfer_lent_by(void* user, int32_t buffer, uint32_t lender_context, uint32_t rights) {
    (void)user;
    return wasmos_xfer_buffer_lent_by(buffer, (int32_t)lender_context, (int32_t)rights);
}

static const vt_pty_xfer_t g_pty_xfer = {vt_xfer_read, vt_xfer_write, vt_xfer_lent_by, 0};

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
        vt_tty_t* tty = &source_slot->tty;
        uint8_t fg = (uint8_t)(msg.arg0 & 0xFF);
        uint8_t bg = (uint8_t)(msg.arg1 & 0xFF);
        uint8_t attr = (uint8_t)(msg.arg2 & 0xFF);
        if (fg <= 15u) {
            tty->fg = fg;
        }
        if (bg <= 15u) {
            tty->bg = bg;
        }
        tty->attr = attr;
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

    case VT_PTY_ATTACH_REQ: {
        if (msg.source < 0 || msg.request_id == 0) {
            break;
        }
        int status = vt_slots_pty_attach(
            &g_slots, &g_pty_xfer, vt_context_of(msg.source), msg.arg0, msg.arg1, msg.source);
        (void)vt_ipc_reply_retry(msg.source,
                                 status == WASMOS_OK ? VT_IPC_RESP : VT_IPC_ERROR,
                                 msg.request_id,
                                 status == WASMOS_OK ? msg.arg0 : status,
                                 0);
        break;
    }

    case VT_PTY_FETCH_REQ: {
        if (msg.source < 0 || msg.request_id == 0) {
            break;
        }
        uint32_t generation = 0;
        uint32_t view = 0;
        /* A negative view word is a view of 0 lines back, not a huge one. */
        int status = vt_slots_pty_fetch(&g_slots,
                                        &g_pty_xfer,
                                        vt_context_of(msg.source),
                                        msg.arg0,
                                        msg.arg1 > 0 ? (uint32_t)msg.arg1 : 0u,
                                        &generation,
                                        &view);
        (void)vt_ipc_reply_retry(msg.source,
                                 status == WASMOS_OK ? VT_IPC_RESP : VT_IPC_ERROR,
                                 msg.request_id,
                                 status == WASMOS_OK ? (int32_t)generation : status,
                                 status == WASMOS_OK ? (int32_t)view : 0);
        break;
    }

    case VT_PTY_INPUT_REQ: {
        if (msg.source < 0 || msg.request_id == 0) {
            break;
        }
        uint32_t taken = 0;
        int status = vt_slots_pty_input(&g_slots,
                                        &g_ldisc,
                                        &g_pty_xfer,
                                        vt_context_of(msg.source),
                                        msg.arg0,
                                        msg.arg1,
                                        msg.arg2,
                                        &taken);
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
 * failure (-1).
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
    int32_t slots_rc = vt_slots_init(&g_slots, VT_FIXED_SLOTS, 0u);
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
    vt_start_watch(&g_watch_fs, "fs.vfs", vt_on_fs_bound);
    vt_tty_init(proc_endpoint);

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
        vt_serial_flush();
    }
}
