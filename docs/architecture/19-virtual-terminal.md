## Virtual Terminal Service — I/O Multiplexer

> **Documentation status: Implemented reference.** Every phase of the
> multiplexer model is implemented; the phase tags name the step each part
> belongs to, and the Rollout section lists them. What is not built is listed
> under *Deferred*.

This document describes the `vt` WASM service as the system's single
input/output multiplexer: the framebuffer driver's text-cell IPC, keyboard and
serial input routing, multi-slot switching, escape-sequence parsing, and the
line discipline. Implementation lives in `src/services/vt/vt_main.c`,
`src/services/vt/vt_types.h`, the FBTEXT server every framebuffer driver runs
(`src/drivers/gpu/framebuffer/fbtext_server.c`; variants in doc 20), the UART
drivers
(`src/drivers/tty/serial/serial_core.ts` with the `uart16550` and `pl011` backends), the CLI (`src/services/cli/cli.c`), and the
compositor (`src/services/gfx_compositor/gfx_compositor.zig`). See also
`17-console-io-and-character-device.md` (console hostcalls),
`20-graphics-framebuffer-and-compositor.md` (compositor),
`21-virtual-input-testing-via-virtio-serial.md` (input drivers), and
`09-process-and-ipc.md` (select-set / blocking primitives).

"COM1" in this document means the console UART: COM1 (16550) on x86_64, the
PL011 on aarch64. Both are served by backends of the same UART core, and the
kernel reaches either through `arch_console_uart_*` for its own output.

---

### Role: the VT is the sole I/O multiplexer

Every text console's input and output is routed through a VT **slot**. A slot is
rendered to the framebuffer only when it is the *visible* slot, and mirrored to
serial only when it is the *serial-bound* slot. Keyboard and serial input both
flow into the VT, which routes them to the active slot's reader. This makes the
VT the single point that owns keymap/modifier state, framebuffer arbitration,
and the serial console binding.

#### Slot model (Shipped — phase 5)

| Slot     | Role                                                                   |
|----------|------------------------------------------------------------------------|
| `vt-0`   | GUI — owned by the compositor. No CLI. Not a text slot.                |
| `vt-1`   | System console. Default *visible* and default *serial-bound* slot.     |
| `vt-2..N`| Additional text consoles, each owning its own CLI (spawned lazily).    |

A slot's shell is what reads its input queue, so a slot without one answers
nothing. The vt creates that shell on demand — the first time a slot is made
visible (`VT_IPC_SWITCH_TTY`) or bound to the serial console
(`VT_IPC_BIND_SERIAL_REQ`) — and pins it to that slot through
`PROC_SPAWN_PATH_TTY`, since process-manager's round-robin tty would put the
shell on a different slot's queue. A slot that already has a registered writer
keeps it; the vt never spawns a second shell for one slot. The **console slot's**
shell is the exception: `sysinit.rc` starts it, last, so the first prompt still
means the system is up rather than appearing mid-boot.

Slots live in a growable table (`src/services/vt/vt_slots.h`, an `idtable_t`,
doc 35) and are named by number, which is the table id minus one. The
`VT_FIXED_SLOTS` (4) fixed slots vt-0..vt-3 are allocated first at init and
exist for the vt's lifetime. Each fixed slot's cell grid comes from the vt's
libc heap, sized for the maximum geometry (`VT_SLOT_CELLS`, 160 x 64 cells of
16 bytes: 160 KiB); a pseudo slot has none.

**vt-1 is an ordinary text slot that also shows the kernel log.** Its stream is
the output of its own processes (its shell and what that shell runs) merged with
the kernel log, a whole log line at a time (see *Output routing*). No other slot
shows the kernel log.

#### Two independent selectors (Shipped — phase 5)

| Selector           | Default | Set by                                            |
|--------------------|---------|---------------------------------------------------|
| *visible* slot     | `vt-1`  | `Ctrl+Shift+Fn` / `VT_IPC_SWITCH_TTY` (`tty N`)   |
| *serial-bound* slot| `vt-1`  | `VT_IPC_BIND_SERIAL_REQ` (`tty -s N`)             |

The two are named by separate commands rather than inferred from which channel a
command arrived on. Inferring it would make `tty N` mean different things
depending on where it was typed, and would take away the only way a serial-only
session — every headless test, among others — can change what is on screen.
`tty -s 0` is refused (`vt.SERIAL_SLOT_GUI`): vt-0 is the compositor's and cannot
be rendered down a serial line.

A slot captures the output of the processes it controls. Each process has a
**controlling slot** (`process_t.ctty`), fixed at spawn: a shell (`wants_tty`)
gets the slot it was spawned for, and every other process inherits the slot of
the process that asked for it, so an app run from vt-2's shell prints on vt-2.
Services, drivers and anything else started outside a shell have none, and their
output is kernel log. Serial carries the serial-bound slot's stream and nothing
else: with serial bound to vt-2, the kernel log and vt-1's shell are off the
wire.

The compositor requests the visible slot switch to `vt-0` **once**, when the
first UI app appears (`try_switch_to_gfx_tty` → `VT_IPC_SWITCH_TTY 0`), and then
never auto-switches again, except to claim slot 0 from a restarted vt: switching is user-driven from there (`Ctrl+Shift+Fn`
or `tty N`). Binding the serial console elsewhere leaves the screen alone, and
vice versa. Binding serial to a slot without a shell spawns one there (*Lazy CLI
Spawn*), so the line always gets something to answer it.

**Framebuffer ownership (phase 5, Shipped).** The compositor owns the framebuffer
only while `vt-0` is the visible slot: it draws to it exclusively when visible
and relinquishes it (draws nothing) when a text slot is shown, so it never fights
the vt's text render. The vt is the authority — on every switch it sends
`VT_IPC_VIS_NOTIFY` (arg0 = whether `vt-0` is now visible) to the compositor,
which resumes drawing (with a full repaint) or stops accordingly. The "hidden"
notify is sent before the vt repaints the text slot, but it is one message in
the compositor's queue: a frame the compositor composes before reaching it lands
in the framebuffer after that repaint. So the compositor answers every hide with
`VT_IPC_VIS_RELEASED`, sent once it has stopped drawing, and the vt repaints the
visible text slot again on that answer. The text slot is on screen at once, and
it is the framebuffer's last writer once the compositor confirms it has stopped.
The repaint at the switch never waits for the compositor, so a compositor that
has stopped answering cannot keep the text console off the screen. The
notify carries the switch generation the change belongs to, and the answer
echoes it. The vt takes an answer only from the vt-0 key sink and only for the
current generation. The compositor takes the notify only from the vt it has
bound. The compositor claims the notify/key-forward endpoint on its first switch
to `vt-0`; a later `tty 0` that only changes the visible slot does not reclaim it.

#### Per-slot output fan-out (Shipped — phase 5)

Each slot's output goes to: its own cell/scrollback buffer **always**; the
framebuffer **iff** it is the visible slot; serial **iff** it is the
serial-bound slot.

---

### Component topology

```
keyboard driver ─KBD_IPC_KEY_NOTIFY─▶ vt ◀─VT_IPC_SERIAL_INPUT_REQ─ serial driver (IRQ)
                                       │  single scancode decoder
                                       │  slot mux · escape parser · line discipline
        ┌──────────────┬───────────────┼───────────────┬──────────────────┐
        │ VT_IPC_KEY_  │ VT_IPC_INPUT_ │ FBTEXT_IPC_*   │ serial_owner_    │
        │ FORWARD      │ NOTIFY (push) │ (cell/cursor)  │ write (host call)│
        ▼              ▼               ▼                ▼                  │
   gfx-compositor    CLI (awaits)   framebuffer driver  COM1 TX            │
   (vt-0 keys)       drains slot    (blit surface)      (serial-bound slot)│
                                                                           │
   kernel console ring ──────────────▶ vt ◀────────────────────────────────┘
   (klog + every process's console_write, slot-tagged records)
```

`vt` is the sole owner of the framebuffer driver's text-cell endpoint and, once
it has registered the console ring, of COM1 output. Output reaches it through the
console ring rather than IPC; `vt` merges each slot's stream, parses escapes,
updates per-slot cell state, forwards cell/cursor/scroll operations to the
framebuffer driver only for the visible slot, and transmits the serial-bound
slot's stream.

---

### VT Service Manifest

Source: `src/services/vt/linker.metadata`

| Field                    | Value               |
|--------------------------|---------------------|
| `kind`                   | `service`           |
| `entry`                  | `initialize`        |
| `native`                 | `false` (WASM), linked `-pie` with `-lterm` |
| `stack_pages`            | 16 (64 KB)          |
| `heap_pages`             | 256 (1 MB)          |
| `[link] initial_memory`  | 1572864 (1.5 MiB)   |
| `[link] max_memory`      | 33554432 (32 MiB)   |
| `[deps] wants`           | `fb`, `kbd`, `sin`, `fs.vfs` |
| `[deps] provides`        | `vt`                |
| Capabilities             | `ipc.basic`; `console.owner` (the console ring, COM1); `sysfs.register` (`/dev/tty`, `/sys/tty`); `system.control`, `svc.control`, `keyring.admin`, `apps.install`, `fs.inspect` (held only to start the shell, which holds them, doc 10 "Signed Packages") |

The vt is a position-independent main module (doc 41): its link set is
`vt.wap`, `libc.wlp` and `libterm.wlp`, all in the vt's one linear memory, each
with its own shadow stack (the vt's 64 KiB from `stack_pages`, 64 KiB per
library). `max_memory` bounds the whole set. Each text slot's terminal holds
its main and alternate screens at 24 bytes a cell (libtsm's `struct cell` on
wasm32), about 0.5 MiB for a 160x64 slot, and keeps no scrollback. A pseudo
slot has no terminal in the vt: it costs a mapping of its master's ring
buffer -- at most `VT_PTY_RING_MAX_BYTES` rounded up to `VT_PTY_PAGE_BYTES`,
since the vt refuses a buffer larger than its ring and a ring another slot
streams into -- and a backlog of up to `VT_PTY_BACKLOG_MAX` (256 KiB) while
the ring is full.
Pseudo slots are held to `VT_PTY_SLOTS_MAX` open at once across all masters
and `VT_PTY_PER_OWNER_MAX` per master (`vt_slots.h`), which keeps their worst
case inside `max_memory`.

Every terminal is opened at the default grid. A text slot takes the
framebuffer's geometry with every other text slot when a display comes up
(`vt_slots_follow_framebuffer`), growing its screens then. The vt's heap is the libc allocator
(`src/libc/src/stdlib.c`), whose `free` takes constant time and whose `malloc`
walks only the free blocks: libtsm allocates and frees a line for every line a
screen scrolls.

The vt follows its four peers with service-name watches (`wasmos_sys_svc_watch_t`)
instead of looking them up once: each is used from the moment it registers, a
peer's `WASMOS_IPC_HANGUP` drops it, and a restarted one is bound again. All
traffic runs through one libsys event loop on `g_vt_ep`.

---

### TTY State

Source: `src/services/vt/vt_types.h`. Every slot but the GUI slot owns a
terminal, a `wasmos_term_t` of libterm.wlp (`wasmos/libterm.h`, see "Escape
Sequence Parser"), which holds the screen, the scrollback, the cursor, the
current colours and attributes and every terminal mode. `cells` and the cursor
fields are that terminal's screen as last drawn (`vt_slot_sync`), the form the
framebuffer reads. `vt_cell_t` is libterm's `wasmos_term_cell_t`
(`wasmos/term_cell.h`), which is also `fbtext_blit_cell_t`: 16 bytes, two
tagged colour words and the attribute bits (doc 20, "Cell Rendering"). A
pseudo slot has neither: its `cols`/`rows` are the window size its master
set, and its output goes to the master as bytes.

```c
typedef struct {
    uint32_t ch;   /* Unicode code point; 0 for an empty cell or a space   */
    uint32_t fg;   /* colour word: tag in bits 31..24 (default, palette    */
    uint32_t bg;   /*   index 0..15 in ANSI order, or direct 0xRRGGBB)     */
    uint16_t attr; /* WASMOS_TERM_ATTR_* (bold, dim, italic, underline,    */
                   /*   blink, inverse, strike, wide left/right half)      */
    uint16_t pad;
} wasmos_term_cell_t; /* vt_cell_t, fbtext_blit_cell_t */

typedef struct {
    uint32_t    slot;        /* number of the slot that holds this tty */
    uint16_t    cols, rows;  /* text geometry; the grid's row stride is cols */
    uint16_t    cursor_row, cursor_col; /* as last drawn */
    uint8_t     cursor_visible;
    uint8_t     input_echo, input_canonical;
    uint16_t    input_q_head, input_q_tail;
    uint16_t    input_line_len, input_line_cursor;
    uint8_t     input_history_count, input_history_head;
    int8_t      input_history_nav;
    uint8_t     input_q[256];
    uint8_t     input_line[128];
    uint8_t     input_history[8][128];
    uint8_t     input_history_len[8];
    wasmos_term_t *term; /* the slot's terminal; NULL for the GUI and pseudo slots */
    vt_cell_t  *cells;   /* drawn grid; VT_SLOT_CELLS entries, rows x cols used;
                          * NULL for a pseudo slot */
} vt_tty_t;
```

`vt_slot_t` (`src/services/vt/vt_slots.h`) is the table element:

```c
typedef struct {
    idtable_header_t header;   /* first member; header.id == number + 1 */
    uint32_t number;
    vt_slot_kind_t kind;       /* VT_SLOT_GUI 0, VT_SLOT_TEXT 1, VT_SLOT_PSEUDO 2 */
    vt_tty_t tty;
    vt_outmux_t outmux;        /* output merge, vt_outmux.h */
    int32_t reader_ep;         /* -1 = none; for vt-0 the compositor's key/visibility sink */
    int32_t writer_ep;         /* VT_IPC_REGISTER_WRITER, -1 = none */
    uint8_t cli_spawned;       /* the vt has asked for a shell on this slot */
    /* Pseudo slots only (VT_PTY_STREAM_REQ): */
    vt_stream_t stream;        /* the master's ring and the backlog, vt_stream.h */
    int32_t pty_ring_borrow;   /* the borrow behind the mapped ring, -1 = none */
    int32_t pty_doorbell;      /* the master's notification endpoint, -1 = none */
    uint8_t dirty;             /* output reached the terminal since its last draw */
} vt_slot_t;
```

The table (`vt_slots_t`) also holds the callback every slot's terminal answers
through (`vt_slots_t.reply`, `vt_term_reply` in `vt_main.c`): an answer to a
query the program wrote, or an encoded key, enters the slot's input queue past
line editing and echo. A pseudo slot has no terminal in the vt; its master's
terminal answers through `VT_PTY_INPUT` (see "Pseudo Slots", Input).

#### Constants

| Constant                    | Value | Meaning                                    |
|-----------------------------|-------|--------------------------------------------|
| `VT_FIXED_SLOTS`            | 4     | Fixed slots created at init (vt-0..vt-3)   |
| `VT_COLS_DEFAULT`           | 80    | Default columns (used when FB unavailable) |
| `VT_ROWS_DEFAULT`           | 25    | Default rows                               |
| `VT_MAX_COLS`               | 160   | Maximum columns of a text slot after geometry clamp |
| `VT_MAX_ROWS`               | 64    | Maximum rows of a text slot after geometry clamp |
| `VT_FB_SEND_RETRIES`        | 1024  | IPC retry limit for a cursor move          |
| `VT_FB_SWITCH_CTRL_RETRIES` | 8192  | IPC retry limit for switch control ops and grid blits |
| `VT_IPC_REPLY_RETRIES`      | 1024  | IPC retry limit for client replies         |
| `VT_PTY_SLOTS_MAX`          | 8     | Pseudo slots open at once across all masters |
| `VT_PTY_PER_OWNER_MAX`      | 4     | Pseudo slots one master holds at once      |
| `VT_PTY_INPUT_MAX`          | 256   | Bytes one `VT_PTY_INPUT_REQ` feeds at most |
| `VT_PTY_MAX_COLS` / `_ROWS` | 1024  | Largest window size `VT_PTY_WINSIZE_REQ` takes (`vt_pty.h`) |
| `VT_PTY_BACKLOG_MAX`        | 256 KiB | Output a pseudo slot holds back while its ring is full (`vt_pty.h`) |
| `VT_OUTMUX_LINE_MAX`        | 256   | Columns of an open line the merge can repaint; also the log-line buffer |
| `VT_KLOG_RING_CAPACITY`     | 16384 | Data bytes of the console ring             |
| `VT_KLOG_CONSUMED_REPORT_BYTES` | 4096 | Drained bytes between two `wasmos_console_ring_consumed` calls |

#### Global State

| Variable              | Init | Meaning                                           |
|-----------------------|------|---------------------------------------------------|
| `g_vt_ep`             | -1   | VT's own IPC endpoint                             |
| `g_fb_ep`             | -1   | Framebuffer driver endpoint                       |
| `g_kbd_ep`            | -1   | Keyboard driver endpoint                          |
| `g_serial_in_ep`      | -1   | Serial driver endpoint (service name `sin`)       |
| `g_fs_ep`             | -1   | Filesystem endpoint, for the keymap files         |
| `g_active_tty`        | 1    | Visible slot index (`VT_KLOG_TTY`, the system console) |
| `g_serial_tty`        | 1    | Serial-bound slot index (`VT_IPC_BIND_SERIAL_REQ`) |
| `g_slots`             | —    | Slot table (`vt_slots_t`, an `idtable_t` of `vt_slot_t`) |
| `g_switch_generation` | 1    | Monotonic counter, incremented on each switch     |
| `g_switch_barrier`    | 0    | Set to 1 during an in-progress switch             |
| `g_ctrl_down`         | 0    | Ctrl modifier state                               |
| `g_shift_down`        | 0    | Shift modifier state                              |
| `g_altgr_down`        | 0    | AltGr modifier state                              |
| `g_feed_slot`, `g_feed` | —  | Output bytes on their way into one slot's terminal, fed in runs and flushed before every writer returns |
| `g_klog_ring_ready`   | 0    | Set once the console ring is registered; serial output starts then |
| `g_vt_cols`           | 80   | Active column count (updated from FB geometry)    |
| `g_vt_rows`           | 25   | Active row count (updated from FB geometry)       |

---

### Framebuffer Driver IPC Interface

`vt` is the only caller of the framebuffer driver's text-cell endpoint. The
framebuffer driver is a **pure blit surface**: it renders the cells `vt` sends and
nothing else, except the kernel-log (kmsg) replay at its own startup: the last
screenful of the log's newest 4096 bytes, before it registers. A second client
uses the control opcodes only: the compositor (overlay lock, capabilities and
modes, doc 20), and the display presenter announces itself with
`FBTEXT_IPC_PRESENTER_REQ`.

| Opcode                          | Value | Arguments                                            |
|---------------------------------|-------|------------------------------------------------------|
| `FBTEXT_IPC_CELL_WRITE_REQ`     | 0x600 | *Retired*; value reserved                            |
| `FBTEXT_IPC_CURSOR_SET_REQ`     | 0x601 | arg0=col, arg1=row                                   |
| `FBTEXT_IPC_SCROLL_REQ`         | 0x602 | arg0=n (rows to scroll up)                           |
| `FBTEXT_IPC_CLEAR_REQ`          | 0x603 | (no args; clears full screen)                        |
| `FBTEXT_IPC_CONSOLE_MODE_REQ`   | 0x604 | *Retired*; value reserved                            |
| `FBTEXT_IPC_GEOMETRY_REQ`       | 0x605 | Request; response: arg0=cols, arg1=rows              |
| `FBTEXT_IPC_GFX_OVERLAY_REQ`    | 0x606 | arg0=0 (unlock) / 1 (lock)                           |
| `FBTEXT_IPC_QUERY_CAPS_REQ`     | 0x607 | Request; response: arg0=FBTEXT_CAP_* bitmask, arg1=mode count |
| `FBTEXT_IPC_QUERY_MODES_REQ`    | 0x608 | arg0=index; response: arg0=w, arg1=h, arg2=stride    |
| `FBTEXT_IPC_SET_RESOLUTION_REQ` | 0x609 | arg0=width, arg1=height                              |
| `FBTEXT_IPC_BLIT_ATTACH_REQ`    | 0x60A | arg0=buffer_id, arg1=borrow_id, arg2=cols, arg3=rows |
| `FBTEXT_IPC_BLIT_GRID_REQ`      | 0x60B | arg0=cols, arg1=rows (repaint the attached grid)     |
| `FBTEXT_IPC_GEOMETRY_CHANGED`   | 0x60C | Notify: arg0=cols, arg1=rows after a mode set        |
| `FBTEXT_IPC_PRESENTER_REQ`      | 0x60D | Display presenter → driver: report damage to me (doc 20) |
| `FBTEXT_IPC_RESP`               | 0x680 | Acknowledgment from framebuffer                      |
| `FBTEXT_IPC_ERROR`              | 0x6FF | Error from framebuffer                               |

**Grid blit.** Cells reach the framebuffer driver only through the grid
blit. `vt` owns a transfer buffer of `VT_BLIT_MAX_CELLS` (160 x 64) 16-byte
cells, 160 KiB (`fbtext_blit_cell_t[]`, which is `vt_cell_t` and the driver's
`fbtext_cell_t`): `BLIT_ATTACH` (once per framebuffer bind, once the
`GEOMETRY_REQ` answer is in) lends it to the driver with READ to map;
`BLIT_GRID` (per repaint) tells the driver to render `cols*rows` cells from it
in one shot. The attach is an intent: a refusal (`FBTEXT_IPC_ERROR`) is logged
and leaves the text plane blank until the framebuffer binds again; an attach
that failed before it was sent is retried by the next repaint. The driver
refuses a grid larger than the buffer lent (`gfx.INVALID`), and holds one grid
mapping at a time: a re-attach unmaps the grid it supersedes, and the vt's
hangup unmaps its grid. One IPC per repaint, rather
than one per cell, keeps a full-screen repaint from overflowing the driver's
queue. Console-ring drains use the blit too: rendering is deferred for the
whole drain and the visible slot is repainted once at its end.

`FBTEXT_IPC_CELL_WRITE_REQ` is **retired**: a cell's two colour words do not
fit the IPC arguments, and every repaint is a whole grid. The opcode value
stays reserved in `abi/opcodes.yaml`.

**Geometry.** `vt` asks for the text geometry (`GEOMETRY_REQ`) when a
framebuffer driver binds, and the driver pushes `GEOMETRY_CHANGED` to the
endpoint that attached the blit grid whenever a `SET_RESOLUTION` changes it.
Either way `vt` re-lays every slot it renders on the framebuffer (GUI and
text) out in place (`vt_slots_follow_framebuffer` -> `vt_slot_regrid`: the
top-left part that fits is kept, cursors are clamped) and repaints the visible
text slot. Each slot holds its own geometry (`vt_tty_t.cols`/`rows`); a pseudo
slot's is the window size its master sets. The driver renders `BLIT_GRID` at its own column count, so a grid laid
out for any other geometry would reach the screen sheared. The blit buffer is
sized for `VT_BLIT_MAX_CELLS` and is not re-attached on a change.

`FBTEXT_IPC_CONSOLE_MODE_REQ` is **retired**: the drivers drain no console ring,
so there is no console mode to toggle. The opcode value stays reserved in
`abi/opcodes.yaml`. `FBTEXT_IPC_GFX_OVERLAY_REQ` gates whether the compositor or
the VT owns the framebuffer.

---

### VT Public IPC Interface

| Opcode                    | Value  | Caller → vt / vt → peer                                |
|---------------------------|--------|--------------------------------------------------------|
| `VT_IPC_WRITE_REQ`        | 0x700  | *Retired.* Output arrives through the console ring; value reserved |
| `VT_IPC_READ_REQ`         | 0x701  | Drain next input byte; arg0=slot index                 |
| `VT_IPC_SET_ATTR_REQ`     | 0x702  | Set fg/bg/attr; arg0=fg, arg1=bg, arg2=attr            |
| `VT_IPC_SWITCH_TTY`       | 0x703  | Switch visible slot; arg0=slot index. RESP arg0=switch_generation, arg1=active slot |
| `VT_IPC_GET_ACTIVE_TTY`   | 0x704  | Query; reply: arg0=switch_generation, arg1=active_tty  |
| `VT_IPC_REGISTER_WRITER`  | 0x705  | Register caller as writer; arg0=slot index. RESP arg0=switch_generation, arg1=slot |
| `VT_IPC_SET_MODE_REQ`     | 0x706  | Set input mode bits; arg0=mode flags. RESP arg0=mode, arg1=slot |
| `VT_IPC_SERIAL_INPUT_REQ` | 0x707  | *(phase 1)* serial driver → vt: RX bytes for bound slot |
| `VT_IPC_BIND_SERIAL_REQ`  | 0x708  | Bind serial to slot; arg0=slot (≥1). RESP arg0=bound slot |
| `VT_IPC_RESP`             | 0x780  | Success response                                       |
| `VT_IPC_INPUT_NOTIFY`     | 0x781  | *(phase 2)* vt → reader: input available on your slot  |
| `VT_IPC_KEY_FORWARD`      | 0x782  | *(phase 3)* vt → compositor: key event for vt-0        |
| `VT_IPC_VIS_NOTIFY`       | 0x783  | *(phase 5)* vt → compositor: arg0=1 if vt-0 is now visible, else 0; arg1=switch generation |
| `VT_IPC_KLOG_NOTIFY`      | 0x784  | *(phase 5)* kernel → vt: records pending in the console ring |
| `VT_IPC_VIS_RELEASED`     | 0x786  | compositor → vt: answers a hide once the compositor has stopped drawing; arg0=the notify's generation |
| `VT_IPC_ERROR`            | 0x7FF  | Error response; arg0=packed vt-domain code (`abi/errors.yaml`) |

`VT_PTY_OPEN_REQ`, `VT_PTY_INPUT_REQ`, `VT_PTY_CLOSE_REQ`, `VT_PTY_STREAM_REQ`
and `VT_PTY_WINSIZE_REQ` (0x709, 0x70C–0x70F) are the pseudo-slot master
protocol, and `VT_IPC_GET_WINSIZE_REQ` (0x710) any process's query of its
controlling slot's window size; see *Pseudo Slots*. `VT_IPC_SET_KEYMAP_REQ`
(0x711) switches the keyboard layout; see *Keyboard Layouts*.

`VT_IPC_SET_ATTR_REQ` and `VT_IPC_SET_MODE_REQ` carry no slot: they apply to the
slot whose reader or writer the sender is, and any other sender is refused with
`vt.NO_TTY_FOR_SOURCE`. An unknown request is answered `vt.UNSUPPORTED_REQUEST`.

#### VT_IPC_READ_REQ Response

- `VT_IPC_RESP`, arg0=0, arg1=byte: byte available
- `VT_IPC_RESP`, arg0=1, arg1=0: queue empty

A failure is `VT_IPC_ERROR`: `vt.BAD_TTY_ID` for a slot that does not exist,
`vt.READER_BUSY` when another endpoint is the slot's reader, `vt.PTY_NOT_CTTY`
on a pseudo slot the caller is not controlled by.

The first client to read from a slot claims its reader role
(the slot's `reader_ep`). Readers are notified via `VT_IPC_INPUT_NOTIFY` when
input arrives and drain with `VT_IPC_READ_REQ` (no polling).

#### VT_IPC_SERIAL_INPUT_REQ *(Shipped — phase 1)*

The vt subscribes to the serial driver (`SERIAL_IPC_SUBSCRIBE_REQ`), which then
forwards COM1 RX bytes to `vt`, packed one byte per argument word (`arg0[7:0]`
to `arg3[7:0]`) with the count (1–4) in `arg0[27:24]`. `vt` feeds them into the **serial-bound slot** (`g_serial_tty`,
default 1) through the same line discipline as keyboard input.

#### VT_IPC_INPUT_NOTIFY *(Shipped — phase 2)*

Fire-and-forget push from `vt` to the slot's `reader_ep`, `arg0` = slot, sent
when the slot's input queue goes from empty to non-empty. The reader (a CLI)
blocks on its VT endpoint and drains via `VT_IPC_READ_REQ` until the queue is
empty.

#### VT_IPC_KEY_FORWARD *(Shipped — phase 3)*

When `vt-0` is the active slot, `vt` forwards each key event to the compositor
instead of injecting bytes into a text slot: `arg0` = decoded character (0 if
none), `arg1` = raw scancode, `arg2` = flags (bit 0 down, bit 1 extended, bit 2
shift, bit 3 ctrl, bit 4 AltGr). The compositor does not subscribe to the
keyboard driver.

#### Input Mode Flags

| Constant                  | Value | Meaning                                 |
|---------------------------|-------|-----------------------------------------|
| `VT_INPUT_MODE_RAW`       | 0     | Raw; bytes pass directly to input queue |
| `VT_INPUT_MODE_CANONICAL` | 1<<0  | Line-buffered; commit on Enter          |
| `VT_INPUT_MODE_ECHO`      | 1<<1  | Echo input back to the slot cell grid   |

---

### Input Routing

#### Keyboard → VT → active slot *(Shipped — phase 3)*

The VT is the sole scancode decoder. `KBD_IPC_KEY_NOTIFY` (fire-and-forget) is
decoded once into a canonical key event using a 3-layer keymap
(`plain`/`shift`/`altgr`) plus modifier state (Ctrl/Shift/AltGr), up/down, and
the extended flag. The key event is then projected per active slot:

- **vt-0:** forwarded to the compositor as `VT_IPC_KEY_FORWARD`.
- **vt-x (text):** run through the line discipline into bytes / escape sequences,
  then the reader is push-notified.

Every shell reads its own slot's queue, so a background shell needs no gate: no
key reaches it while its slot is not visible.

#### Serial → VT → serial-bound slot *(Shipped — phases 1 and 2)*

The UART driver (`src/drivers/tty/serial/serial_core.ts` with its `uart16550`
or `pl011` backend) enables the RX interrupt, routes its line to its endpoint
(IRQ4 for COM1; the PL011's GIC SPI, INTID 33, on aarch64) with
`irq_route_ipc` (the model `keyboard.ts` uses for IRQ1),
waits in its event loop, and on each `WASMOS_IPC_IRQ_EVENT_TYPE (0xFF00)` reads the ready RX
bytes, forwards them to `vt` as `VT_IPC_SERIAL_INPUT_REQ`, and acks its line
(`irq_ack`).
When the route cannot be set up the driver polls the UART instead. The kernel
keeps COM1 **TX** for early boot and panic and never consumes COM1 RX: bytes
typed before the driver starts wait in the UART for it, and the driver answers
the kernel's `SERIAL_DRIVER_READ_REQ` (`wasmos_console_read`, doc 17) as empty.

---

### Output Routing

- **Per-slot fan-out (phase 5, Shipped):** the slot's terminal always, with
  each `\n` fed as `\r\n` (ONLCR, the Unix tty output default; the terminal's
  own line feed only moves down, and line-feed/new-line mode is not used
  because a program can reset it and it changes what Enter sends); serial iff
  the slot is serial-bound, with the bytes as written. The framebuffer shows
  the visible slot: output marks the slot dirty, and once a batch of output is
  in -- after each console-ring drain and after each message the main loop
  handles -- the visible slot, if dirty and no switch is in progress, is drawn
  from its terminal (`wasmos_term_draw` into `tty.cells`) and repainted with
  one `FBTEXT_IPC_BLIT_GRID_REQ` (`vt_render_active`). The terminal reports no
  scroll or damage, so every repaint is the whole grid; `FBTEXT_IPC_SCROLL_REQ`
  is not used for output.
- **Framebuffer exclusivity (phase 5):** the framebuffer is owned by exactly one
  of {compositor (vt-0), the VT's text render of one vt-x}. The compositor takes
  it by asking `vt` to switch to vt-0 and by locking the overlay
  (`FBTEXT_IPC_GFX_OVERLAY_REQ 1`); it releases by switching back to a text slot.
  Single-owner-per-frame removes the competing-writer flicker.
- **Console ring (phase 5, Shipped):** all console output reaches the VT through
  one VT-owned SPSC ring (`wasmos/ringbuf.h`) overlaid on a `BUFFER_KIND_TRANSFER`
  xfer-buffer — the same zero-copy transport the socket rings use. The VT acquires
  and maps the buffer, `wasmos_ringbuf_init`s it, and registers its id with the
  kernel (`klog_register_ring`), which requires the `console.owner` capability
  (only the vt's manifest declares it; a later registration replaces the
  earlier one). The kernel holds the ring by physical address without a pin,
  so the registration ends with its owner: the reap path drops it
  (`klog_release_ring`) before the owner's transfer buffers are freed. Until a
  restarted vt registers its own ring, console text goes straight to COM1. The kernel then publishes into it, through
  one handle it keeps for the registration (so its private `write` shadow persists,
  `wasmos/ringbuf.h`), as
  length-prefixed records of a 32-bit little-endian slot number plus up to 255
  bytes of text, framed by `vt_console_record_encode` / `vt_console_record_slot`
  (`VT_CONSOLE_SLOT_KLOG`, `wasmos_driver_abi.h`; `tests/unit/test_console_record.c`).
  A process's controlling slot (`process_t.ctty`) is 32 bits wide as well, so no
  slot number is truncated between the writer and the vt:
  - kernel log (`serial_write`, `klog_write`) as slot `VT_CONSOLE_SLOT_KLOG` (0),
    drained into vt-1;
  - every process's `wasmos_console_write` / native `api->console_write` as its
    controlling slot (`console_write_tty`), or as kernel log when it has none.

  The VT drains the ring on each wake of its main loop. It registers its own
  endpoint as the ring's **doorbell** in the same call: the kernel raises a flag
  on the logging path and delivers `VT_IPC_KLOG_NOTIFY` from the scheduler loop
  (`klog_poll`), never from the write path itself, which runs under the serial
  lock and possibly in interrupt context. The notify carries no payload: waking
  the VT's `wasmos_ipc_select_one` is its whole purpose. Without it an idle VT
  holds pending output until unrelated traffic arrives.
- **Serial ownership (phase 5, Shipped):** registering the console ring hands COM1
  output to the VT. From then on the kernel does not transmit what it publishes;
  the VT transmits the serial-bound slot's stream through `serial_owner_write`, a
  host call only the ring's registrant may make, which reaches neither the ring
  nor the kernel log. What the kernel transmits directly is limited to: output
  before the ring is registered (early boot) or after the VT released it, and the
  unlocked panic/NMI path below.
- **One writer of COM1 (Shipped):** once the vt has registered its console
  ring, it is the only writer of COM1: nothing the kernel or a process writes
  reaches the line around it, so text on serial is never spliced into another
  line. A process writing to its own slot gets backpressure: when the ring
  cannot take its text, `console_write_slot` parks the writer on the kernel's
  console-space event and publishes the rest once there is room; the VT wakes
  it with `wasmos_console_ring_consumed`, which it calls every 4 KiB of a drain
  and at its end. The writer waits as long as the VT makes no room, which is
  why a ring that cannot hold one maximum-sized record is refused at
  registration (`kernel.CONSOLE_RING_TOO_SMALL`). Kernel log
  may not wait (it is written from interrupt handlers, the scheduler and under
  the logging lock), so it is queued instead: the kmsg ring holds every
  kernel-log byte, and the kernel keeps one cursor into it (`klog_backlog.h`),
  publishing from it after each append and each VT drain as far as the ring
  has room; a VT that registers a new ring in place of a live one keeps that
  backlog, so the kernel log behind the old ring goes into the new one. Kernel log the kmsg ring overwrote before the VT took it is replaced
  by one `[kernel log: N bytes not shown]` line; the kernel-log port and `dmesg`
  have it. What a writer that may not wait (the VT itself, a caller with no
  thread) cannot fit is kept as kernel log the same way. Two exceptions remain,
  both where the VT may never drain again: unlocked writes (panic, NMI, stall
  diagnostics) go to COM1 directly; and when the VT releases its ring the
  kernel transmits the backlog and everything after it on COM1 itself. An
  unlocked write is skipped by the backlog when it is exactly what would be
  published next (`klog_backlog_skip`, one compare-and-swap, since it may not
  take the lock), so it is not shown twice; only when earlier kernel log is
  still queued ahead of it does the VT show it again, in its place.
- **Kernel-log port (phase 5, Shipped):** the kernel log alone, complete and in
  order whatever the vt is doing and whichever slot COM1 is bound to, on a port
  of its own; it never carries a process's slot output. Two ports provide it:
  - **virtio console (default):** the `virtio-serial` driver
    (doc 15) subscribes to the kmsg ring, replays it from the oldest retained
    byte, and writes every new record to port 0 of a virtio console, which the
    QEMU configuration connects to a host file. It needs no kernel support and
    works the same on every architecture, but carries nothing the ring had
    already overwritten when the driver started (reported by a
    `[virtio-serial] ... not retained` line) and nothing after the driver is
    gone: no panic, no end of a shutdown.
  - **COM2 (x86_64):** with `log.serial=com2` on the kernel command line
    (`\kernel.cmdline`, `boot.h`), the kernel transmits every kernel-log write
    on the second UART itself, from a replay of the early log onward, through
    a panic and with no driver involved; the port for a boot that never reaches
    user space. A COM2 with no UART behind it is detected (scratch-register
    probe) and ignored.
  The shipped `\kernel.cmdline` selects neither, so the virtio console is the
  port; the test harness captures whichever `QemuConfig.klog_port` names.
- **Line merge (phase 5, Shipped):** a slot's writers produce partial lines — a
  prompt waits for input, the shell echoes one keystroke at a time — while the
  kernel log produces whole lines at arbitrary moments. `vt_outmux`
  (`src/services/vt/vt_outmux.c`) merges the two per slot so that a log line is
  emitted whole and never inside a writer's open line: a log line that arrives
  while one is open erases it, prints, and repaints the open line after it with
  the cursor back on the writer's column. A typed command therefore stays
  contiguous on screen and on serial however late a service logs. The open line
  is tracked as the terminal renders it, one byte per column plus the cursor:
  `\r` returns to the start of the cursor's row and `\b` moves one column left
  without erasing, so a shell's `\b \b` correction leaves a blank and does not
  accumulate. The line wraps at the vt's width, deferred as the terminal defers
  it (a character in the last column leaves the cursor on that row until the
  next one), so the erase is `\r` + `CSI K` on one row and `\r` + `CSI n A` +
  `CSI J` from the line's first row when it wrapped. An unterminated log tail waits for its newline (or
  for 256 bytes); an open line that cannot be modeled by column -- longer than
  256 columns, or holding an escape sequence or another control byte -- is not
  repainted, and the log line starts below it instead.
- **Panic bypass:** panic/fault output writes COM1 directly (`serial_printf_unlocked`
  and the other unlocked writers never use the console ring) and paints the
  framebuffer directly (`framebuffer_panic_write`, `src/kernel/framebuffer.c`;
  on x86_64 `panic_render_screen`, `arch/x86_64/cpu_x86_64.c`),
  bypassing the ring and the VT — the kernel may be in an illegal state, and the
  VT may be what failed.

---

### Keyboard IPC Interface

| Opcode                   | Value | Direction            | Meaning                                  |
|--------------------------|-------|----------------------|------------------------------------------|
| `KBD_IPC_SUBSCRIBE_REQ`  | 0x800 | vt → keyboard driver | Register for key notifications           |
| `KBD_IPC_SUBSCRIBE_RESP` | 0x880 | keyboard → vt        | Acknowledgment                           |
| `KBD_IPC_KEY_NOTIFY`     | 0x801 | keyboard → vt        | arg0=scancode, arg1=keyup, arg2=extended |

`KBD_IPC_KEY_NOTIFY` is fire-and-forget (`request_id = 0`). The VT is the sole
subscriber; the driver has room for four.

---

### Escape Sequence Parser

Every text slot's output is interpreted by a terminal of
**libterm.wlp** (`src/libterm`, `wasmos/libterm.h`; doc 41), the vt's only
terminal emulator. Its engine is libtsm (`libs/libtsm`, the Aetf fork,
vendored unmodified as a git subtree): a VT100/VT220/xterm parser with scroll
regions, the alternate screen, insert and delete of characters and lines, tab
stops, origin mode, save and restore of the cursor, the DEC special graphics
set, UTF-8 and wide characters, 256-colour and truecolour SGR, and scrollback.
libtsm's hash table is LGPL-2.1-or-later, so libterm ships only as the shared
library and the vt links it dynamically (`-pie -lterm`); no package carries
it statically.

The vt holds one terminal per text slot (`vt_tty_t.term`; none for the GUI
slot, and none for a pseudo slot, whose master runs its own), opened at the
slot's geometry when the slot is allocated, re-sized with it
(`vt_slot_regrid`) and hard-reset with it (`vt_slot_reset`). It keeps no
scrollback.
A shrinking terminal keeps its rows from the top down to the cursor's and drops
those below it, scrolling the top lines off (into the scrollback) only as far
as the cursor's row needs.

What the terminal answers -- device attributes, a cursor position report --
goes to the program as input: `vt_term_reply` queues it on the slot past line
editing and echo, as a terminal's answer reaches a program through a pty.

`VT_IPC_SET_ATTR_REQ` sets the colours and attributes of the slot's next
output by feeding the terminal the SGR that would set them (`vt_slot_set_attr`;
palette indices 0..15 in ANSI order, bold from attr bit 0); the SGR reaches
neither serial nor the slot's line merge.

---

### Character Rendering

`wasmos_term_draw` renders a terminal's screen, or a view into its scrollback,
into the 16-byte cells the framebuffer reads, and a pseudo slot's master draws
its own terminal the same way (doc 20). How a renderer turns a cell into
pixels is doc 20, "Cell Rendering".

- **Characters:** one code point per cell; a combined symbol shows its base
  character. An empty cell and a space both come out as 0, which every
  renderer draws blank; an underlined space stays a space, so its underline
  shows. A two-column character fills a `WIDE_LEFT` cell holding it and a
  blank `WIDE_RIGHT` cell in its colours; one written in the last column,
  where its right half has no column, is a blank cell in its colours.
- **Colours:** tagged colour words. ANSI colours 0..15 (SGR 30-37, 90-97,
  and `38;5;n` / `48;5;n` below 16) are palette colours in ANSI order, which
  the renderer's theme draws; SGR 39/49 are the default tag, also the
  renderer's. The 256-colour cube and grey ramp (`38;5;16`..`255`) are direct
  RGB at xterm's levels (cube 0, 95, 135, 175, 215, 255; greys 8 + 10n), and
  truecolour (`38;2;r;g;b`) is its RGB.
- **Attributes** are `attr` bits that leave the colours as set: bold, italic,
  underline, blink and inverse; the renderer applies them. Dim and strike are
  bits libtsm does not set (TODO #1218: SGR 2 and 9 are dropped).
- **The cursor** is reported apart from the cells (the draw hides libtsm's own
  inverted cursor cell); the vt sends it with `FBTEXT_IPC_CURSOR_SET_REQ`
  after a repaint. A
  cursor whose wrap is pending (a character filled the last column) shows on
  the last column.

Controls follow the terminal: `\r` returns to column 0, `\n` moves down a row
(the vt feeds `\r\n` for it, "Output Routing"), `\b` moves left one column
without erasing and does not wrap back past column 0, `\t` advances to the next
tab stop. The line discipline therefore echoes an erased character as
`\b \b`.

Nothing writes text to vt-0: it is the GUI slot, and kernel log never targets
it.

---

### TTY Switching

`vt_switch_tty(slot_index)` in `vt_main.c`:

1. Refuse a slot that does not exist (`vt.BAD_TTY_ID`) or a pseudo slot
   (`vt.SWITCH_SLOT_PSEUDO`). Return 0 when the slot is already visible.
2. Set `g_switch_barrier = 1`.
3. If `g_fb_ep < 0` (framebuffer unavailable): logical switch only — increment
   `g_switch_generation`, update `g_active_tty`, clear the barrier, return 0.
4. When leaving vt-0 for a text slot: send the compositor `VT_IPC_VIS_NOTIFY 0`
   (arg1 = the generation this switch produces), then unlock the gfx overlay
   (`FBTEXT_IPC_GFX_OVERLAY_REQ 0`). This comes before the repaint, since the
   framebuffer driver drops cell operations while the overlay is locked. The
   compositor's `VT_IPC_VIS_RELEASED` answer, for the current generation,
   repaints the visible text slot once more (clear and replay).
5. Send `FBTEXT_IPC_CLEAR_REQ`. On failure: clear the barrier, return
   `vt.SWITCH_CLEAR`.
6. `vt_replay_tty(slot_index)`: repaint the target slot -- copy its grid into
   the blit buffer and send one `FBTEXT_IPC_BLIT_GRID_REQ`, retried up to
   `VT_FB_SWITCH_CTRL_RETRIES` while the driver's queue is full. A blit that
   cannot be sent (no grid attached, or the queue stayed full) does not fail
   the switch: it leaves a repaint owed, and the visible slot is repainted at
   the loop's next wake (`vt_render_active`); a later blit carries the whole
   grid, so it replaces the lost one. Nothing wakes the loop for that retry
   itself -- it parks untimed and no event reports room on the driver's queue
   -- so on an idle system the slot stays blank until an unrelated message
   arrives (#1220). A `CLEAR` that cannot be sent when a framebuffer binds or
   re-lays out leaves the repaint owed the same way. On failure (a slot
   without a grid): clear the barrier, return `vt.SWITCH_REPLAY`.
7. Increment `g_switch_generation`. Set `g_active_tty = slot_index`.
8. Emit `VT_TRACE_SWITCH`. Clear `g_switch_barrier`.
9. Switching to vt-0 locks the gfx overlay (`FBTEXT_IPC_GFX_OVERLAY_REQ 1`) and
   sends the compositor `VT_IPC_VIS_NOTIFY 1` (arg1 = the new generation).

`VT_IPC_SWITCH_TTY` then spawns a shell on a text slot that has none (*Lazy CLI
Spawn*); a hotkey switch does not.

#### Switch Error Codes

Packed codes of the `vt` domain (`abi/errors.yaml`, `WASMOS_ERR_VT_*`):

| Code                 | Meaning                                                |
|----------------------|--------------------------------------------------------|
| `BAD_TTY_ID`         | no slot with that number                               |
| `SWITCH_SLOT_PSEUDO` | a pseudo slot is rendered by its master                |
| `SWITCH_CLEAR`       | `CLEAR_REQ` could not be sent to the framebuffer       |
| `SWITCH_REPLAY`      | the slot has no grid to replay                         |
| `SWITCH_MODE_OFF`, `SWITCH_MODE_ON` | deprecated with the console mode; never returned |

---

### Writer and Reader Registration

**Writer** (`VT_IPC_REGISTER_WRITER`): a shell registers its endpoint as the
slot's writer, which tells the vt the slot has a shell (so it spawns no second
one) and routes the shell's mode changes to the slot. Output does not use it:
it arrives through the console ring, tagged by the kernel with the writer's
controlling slot. Conflicts replace the previous owner rather than rejecting,
keeping CLI recovery robust when a prior process exits without an explicit
unregister.

**Reader** (`VT_IPC_READ_REQ`): the first client to read from a slot claims its
reader role (the slot's `reader_ep`) and any other is refused with
`vt.READER_BUSY`. The reader is push-notified (`VT_IPC_INPUT_NOTIFY`) and blocks
between notifications.

---

### Lazy CLI Spawn *(Shipped — phase 5)*

Text slots get their CLI on demand (`vt_spawn_cli_for_slot`): on a
`VT_IPC_SWITCH_TTY` or `VT_IPC_BIND_SERIAL_REQ` that names a text slot with no
registered writer and no earlier spawn (`vt_slot_wants_lazy_cli`), `vt` asks the
process manager (`PROC_IPC_SPAWN_PATH`, detached) to spawn
`/wasmos/system/services/cli.wap` **pinned to that slot** with
`PROC_SPAWN_PATH_TTY(slot)`, instead of the round-robin of `pm_alloc_cli_tty()`
(`src/kernel/process_manager_spawn.c`). The CLI reads its slot from the spawn-info
contract (`wasmos_startup_tty()`). One spawn is in flight at a time; a request
that arrives meanwhile is retried by the next switch to its slot.

The console slot's shell is the supervised unit `cli@tty1`, submitted last by
`sysinit.rc` with `tty=1` and `restart=always`.

---

### Keyboard Scancode Handling

The VT is the single system keyboard decoder (`src/services/vt/vt_keymap.c`,
host-tested in `tests/unit/test_vt_keymap.c`). A layout (`vt_keymap_t`) is four
layers -- plain, Shift, AltGr, Shift+AltGr, XKB's levels 1-4 -- of 128 entries
indexed by the PS/2 set-1 make code without the `0xE0` prefix, so the ISO key
`0x56` and F11/F12 are in range; each entry is a Unicode code point, 0 for none.
With AltGr held the AltGr layers decide where they have a character (Shift
picking Shift+AltGr's) and otherwise the key types as without AltGr. The
built-in layout is US; which file replaces it, and when, is *Keyboard
Layouts*. `vt_keymap_replace()` parses a layout file into an empty layout of
its own and makes that the active one when it has a row, so a key the file has
no row for types nothing (the generator leaves out keys that type nothing in
any level), and a file without rows changes nothing. CapsLock is not tracked;
AltGr is (`vt_keys_t`).

#### Keyboard Layouts

The installed layouts are the files of `/wasmos/system/keymaps/`, one
`<name>.kmap` per layout; a name is 1 to 63 characters of `A-Z a-z 0-9 _ -`,
the first a letter or a digit (`wasmos/keymap.h`), and is checked before any
path is built from it. The vt alone reads them (`vt_keymap_load.c`,
host-tested in `tests/unit/test_vt_keymap_load.c`), each with one
`FS_IPC_READ_PATH_REQ` on its own loop, one read at a time; a file longer than
`VT_KEYMAP_MAX` (8192 bytes, the generator's limit too) is malformed.

**Boot selection.** Once `fs.vfs` registers, the vt reads the boot
configuration `/wasmos/etc/keyboard`, on the system volume (doc 42):
`#` comment lines, then

    layout <name>

A configuration that is missing, empty, names no layout, cannot be parsed or
names an invalid one selects the build's default layout (Kconfig "Default keyboard
layout", `-DVT_KEYMAP_DEFAULT`), and so does a named layout that is not
installed. A malformed layout keeps the built-in US layout, as does a default
whose file cannot be read. Every outcome is logged (`[vt] keymap ...`). A
selection fs-manager's end interrupts is made again, from the configuration,
from the next filesystem; one made is not made again. The build ships a
configuration naming no layout (`scripts/system/keyboard`, staged as
`etc/keyboard`). Restaging the system tree (`stage_esp.py`) and rebuilding
`wasmos.img` install that copy again over a saved one, and a harness session
boots a `snapshot=on` overlay that discards it, unless the test attaches its
own image (`tests/test_keymap.py`). `keymap set --save` rewrites the file in
place: fs-wfs's `RENAME` does not replace an existing name (#1270).

**Switching.** `VT_IPC_SET_KEYMAP_REQ` names a layout in a
`vt_keymap_request_t` (`wasmos/keymap.h`) -- `{version, name_len}` and the
name -- in a transfer buffer the CLIENT owns and lends the vt READ (arg0 =
buffer, arg1 = offset, arg2 = size; doc 12). The sender needs `keymap.set`
(doc 10). That capability gates only the live switch: the boot configuration
is a file on the system volume, protected by nothing but the write
permissions of `/wasmos`, so whoever may write there chooses the next boot's
layout. The vt refuses at once a sender without it
(`vt.KEYMAP_NOT_AUTHORIZED`), a buffer not lent READ by the sender or a
malformed descriptor (`vt.KEYMAP_BAD_REQUEST`), an invalid name
(`vt.KEYMAP_BAD_NAME`), a switch while a layout read is in flight
(`vt.KEYMAP_BUSY`) and one before the boot selection could start
(`fs.NOT_READY`); otherwise it reads the layout and answers from the read's
completion -- a deferred reply, the vt serving other requests meanwhile: RESP
arg0 = the rows applied, or ERROR `vt.KEYMAP_NOT_INSTALLED`,
`vt.KEYMAP_MALFORMED`, `PEER_GONE` when fs-manager ends first, or the read's
code. A failed switch keeps the layout in use. The `keymap` utility
(`src/utils/keymap/`) is its client: `keymap`, `keymap list`, and `keymap set
<name> [--save]`, whose `--save` truncates and writes the boot configuration
in place: a rename over it would be atomic, but QEMU's `fat:rw:` backend
aborts on fs-fat's replacing rename, so the rename waits for the
configuration's move to the system volume (#1239). A write that fails
part-way leaves a file the vt reads as naming no layout.

A switch replaces the layout, not the keyboard state: the modifiers held stay
held and apply to the new layout, and a key held across the switch releases
with the character its press typed (`vt_keys.c`, host-tested in
`tests/unit/test_vt_keys.c`). The active layout's name is
`/sys/tty/keymap` (doc 40), `builtin` while the built-in decodes.

#### Keymap files

A layout file (`scripts/system/keymaps/<layout>[-<variant>].kmap`) is text: `#`
comments, a `name` line and one row per key,

    <scancode> <plain> <shift> <altgr> [<shift+altgr>]

every value hex with a `0x` prefix and every character a code point (`0x20ac`
for the euro sign). A row whose scancode is above `0x7F` or whose character is
not a Unicode scalar value is skipped.

The files are generated, not written: `scripts/gen_keymaps.py` (run with the
repository's `.venv/bin/python`, like the `gen_abi_*` scripts) resolves each
layout of `scripts/buildgen/keymap_layouts.py` from the XKB data of pinned
xkeyboard-config and xorgproto releases, downloaded into `.cache/keymaps` and
checked against their SHA-256. It builds a layout as XKB's rules do, `pc` then
`layout(variant)`, following includes and merging keys a level at a time; maps
each keysym to its code point through `keysymdef.h` (Return as U+000A, the line
terminator; a keysym without a code point, such as a dead key, as 0, so a
`nodeadkeys` variant keeps XKB's spacing characters); and turns evdev keycodes
into set-1 scancodes (keycode less 8 for Linux keycodes 1-88, plus `KEY_RO` and
`KEY_YEN`). The generated files carry their provenance and the data's MIT/X11
licence notice, with `COPYING.xkeyboard-config` beside them, and are checked in,
so a build needs no network; `gen_keymaps.py --check` regenerates and reports a
stale file.

The generator writes every layout and variant xkeyboard-config's evdev rules
list (`rules/base.xml`), skipping with a logged reason one it cannot resolve
or that types nothing, and beside them `scripts/system/keymaps/Kconfig`: the
"Keyboard layouts" menu, one switch per layout
(`WASMOS_KEYMAP_<LAYOUT>`, `us` on by default) with its variants nested under
it (`WASMOS_KEYMAP_<LAYOUT>_<VARIANT>`), and the "Default keyboard layout"
choice over the switched-on ones (`WASMOS_KEYMAP_DEFAULT_<...>`, US by
default). Only switched-on layouts are installed.

#### Modifier Tracking

| Scancode  | Key              | Action            |
|-----------|------------------|-------------------|
| 0x1D      | Ctrl (L + E ext) | `vt_keys_t.ctrl`  |
| 0x2A      | Left Shift       | `vt_keys_t.shift` |
| 0x36      | Right Shift      | `vt_keys_t.shift` |
| 0x38 ext  | AltGr            | `vt_keys_t.altgr` |

A modifier key's press and release update the modifier state and produce no
character. Any other key's press decodes with the modifiers held then, and its
release carries the same character (`vt_keys.c`). On `vt-0` both are also forwarded to the compositor
(`VT_IPC_KEY_FORWARD`, character 0), so a gfx app can bind a modifier as a key of
its own -- Doom's fire (Ctrl) and run (Shift); every other key's flags word
carries the same state for apps that only need chords.

#### TTY Switch Hotkeys

| Condition            | Scancodes          | Action               |
|----------------------|--------------------|----------------------|
| Ctrl+Shift held      | 0x3B–0x3E (F1–F4)  | Switch to vt-0–vt-3  |
| vt-0 is active       | 0x3C–0x3E (F2–F4)  | Switch to vt-1–vt-3  |

#### Extended Key Mapping (raw mode)

The slot's terminal encodes an extended key (`wasmos_term_key`), so the bytes
follow the modes the program set; they enter the input queue through
`vt_term_reply`. With no modifier:

| Scancode | Key       | Normal          | Cursor-key mode (DECCKM) |
|----------|-----------|-----------------|--------------------------|
| 0x48     | Up        | `ESC [ A`       | `ESC O A`                |
| 0x50     | Down      | `ESC [ B`       | `ESC O B`                |
| 0x4D     | Right     | `ESC [ C`       | `ESC O C`                |
| 0x4B     | Left      | `ESC [ D`       | `ESC O D`                |
| 0x47     | Home      | `ESC [ H`       | `ESC O H`                |
| 0x4F     | End       | `ESC [ F`       | `ESC O F`                |
| 0x49     | Page Up   | `ESC [ 5 ~`     | `ESC [ 5 ~`              |
| 0x51     | Page Down | `ESC [ 6 ~`     | `ESC [ 6 ~`              |
| 0x52     | Insert    | `ESC [ 2 ~`     | `ESC [ 2 ~`              |
| 0x53     | Delete    | `ESC [ 3 ~`     | `ESC [ 3 ~`              |

Shift and Ctrl give the xterm modified forms (`ESC [ 1 ; 2 A` for Shift+Up,
`ESC [ 1 ; 5 A` for Ctrl+Up).

In canonical mode, Up/Down arrows instead invoke history navigation
(`Ctrl+P` / `Ctrl+N` semantics) rather than emitting escape sequences, and the
other extended keys are ignored.

For `vt-0` the canonical key event (including extended keys) is forwarded to the
compositor via `VT_IPC_KEY_FORWARD`; `GFX_EVENT_KEY` carries the character, the
scancode, the modifiers and up/down, so GUI apps get arrow and function keys.

`VT_IPC_KEY_FORWARD` carries the full code point (arg0) beside the scancode
(arg1) and the flags (arg2); the compositor's `GFX_EVENT_KEY` carries them as
arg1, arg3 and arg2 (doc 20, "Event Types"). The character is decoded without
regard to Ctrl, so Ctrl+C arrives as `c` with the Ctrl flag.

#### Characters on a text slot

A key's character enters the slot's input as UTF-8 (`vt_input_handle_code_point`),
so a program reads `ö` as `0xC3 0xB6` and `€` as `0xE2 0x82 0xAC`. The two
extended keys that type a character, keypad Enter and keypad `/`, type `\n` and
`/`. Echo and program output are UTF-8 too: libterm decodes them into cells of
code points, and the text console draws each from its bitmap faces, a
character it has no glyph for as a box (doc 20, "Cell Rendering").

#### Ctrl Chord Mapping

Ctrl+key types the control character of the key's plain-layer character when
that is a letter or one of `@ [ \ ] ^ _` (its low five bits, as a Linux console
does; `vt_keymap_control`); any other key types its character as without Ctrl.
Following the plain layer keeps every chord on the key labelled with its letter
in every layout (Ctrl+Z on the German Z key, 0x1A). For example:

| Chord  | US scancode | Byte sent  |
|--------|-------------|------------|
| Ctrl+C | 0x2E        | 0x03 (ETX) |
| Ctrl+N | 0x31        | 0x0E (SO)  |
| Ctrl+P | 0x19        | 0x10 (DLE) |
| Ctrl+U | 0x16        | 0x15 (NAK) |
| Ctrl+W | 0x11        | 0x17 (ETB) |
| Ctrl+[ | 0x1A        | 0x1B (ESC) |

vt-0 receives no text-queue keyboard input; keys route to the compositor.

The graphical terminal (`src/utils/terminal/keys.zig`, `controlKey`) applies
the same rule to the character its key event carries, the one the vt decoded
with the modifiers held. That is the plain-layer character for a letter with or
without Shift, and for any other key without Shift and AltGr, so the terminal
treats `@ [ \ ] ^ _` as a chord only without either. The event does not carry
the plain-layer character itself, which leaves one difference: Ctrl+AltGr on a
letter key (AltGr+Q is `@` on German) sends the AltGr character in the
terminal, where a text slot sends the letter's control character.

---

### Line Discipline (Canonical Mode)

Every slot's input -- keyboard, serial, a pseudo slot's `VT_PTY_INPUT` -- goes
through one line discipline, `vt_ldisc_input` (`src/services/vt/vt_ldisc.c`,
host-tested in `tests/unit/test_vt_ldisc.c`). It reaches the rest of the vt only
through three hooks: echo into the slot, waking the slot's reader when the
input queue goes from empty to non-empty, and `committed`, which receives every
byte committed for the slot's readers whether or not the slot's queue had room.
When `input_canonical = 1` it
processes each byte before it enters the input queue. The line is UTF-8 and is
edited a character at a time:

| Input           | Action                                                     |
|-----------------|------------------------------------------------------------|
| `\r` or `\n`    | Flush `input_line` + `\n` to queue; store in history       |
| `\b` or `0x7F`  | Delete the last character (all its bytes); erase its columns |
| `0x17` (Ctrl+W) | Delete the last word and the blanks after it; erase them   |
| `0x15` (Ctrl+U) | Delete the line; erase its columns; reset nav              |
| `0x03` (Ctrl+C) | Clear line buffer; push `0x03` to queue; echo `^C\n`       |
| `0x10` (Ctrl+P) | Navigate to older history entry (replacing the line)       |
| `0x0E` (Ctrl+N) | Navigate to newer history entry (replacing the line)       |
| `\t`            | Append, as any character                                   |
| `< 0x20`        | Ignored (other control bytes)                              |
| other           | Append to `input_line` (max 127 bytes); echo if set        |

Erasing echoes `\b \b` once per column the deleted text took on the screen
(`src/shared/termline.h`): one for most characters, two for a wide one, none for
a combining mark, and for a tab the columns to its tab stop, recomputed from
the column the line began at, as Linux n_tty does. That column is the slot's
cursor column when the line's first byte is echoed: every byte written to the
slot passes `vt_ldisc_output`, which follows the cursor column (`\r`, `\n`,
`\b`, tabs, escape sequences skipped, UTF-8 widths). A word is n_tty's: word
characters are letters, digits, `_` and everything above U+007F. A character
that would not fit the line is refused whole, never cut into a partial UTF-8
sequence. Rows a long line wraps onto are not followed (#1199).

The shell keeps its slot raw and edits its command line itself with the same
rules (`src/services/cli/cli_line.c`, host-tested in
`tests/unit/test_cli_line.c`): its line starts at the prompt's width, and it
takes Up/Down (`ESC [ A`, `ESC [ B`) for history.

History ring: 8 entries × 128 bytes per slot. `input_history_head` advances on
each commit. Navigation index -1 means the live (uncommitted) line; navigating
back to it leaves an empty line, not the text typed before. Duplicate
suppression: if the newest history entry matches the current line, it is not
re-stored.

In raw mode (`input_canonical = 0`) bytes pass directly to the input queue
without buffering or editing. Echo still applies if `input_echo = 1`.

**`/dev/tty` readers.** vt serves the sysfs stream `devices/char/tty`
([sysfs](40-sysfs.md), "`tty`"; `src/services/vt/vt_ttydev.c`, host-tested in
`tests/unit/test_vt_ttydev.c`). Each open descriptor is bound to its opener's
controlling slot and has a queue of its own (256 bytes, dropping when full, as
the slot's does); the `committed` hook copies every committed byte to each
descriptor bound to the slot, so the shell and every reader see the same input
and none takes a byte from another. A descriptor's READ waits while its queue
is empty and is answered after the message that committed input, with what
the queue holds up to the READ's length: a line committed at once arrives
together, and on a slot the shell keeps raw, a READ returns the bytes typed so
far. When a pseudo slot closes, its descriptors read
end of file and refuse writes (`vt.TTY_HUNG_UP`). vt serves the stream on an
endpoint of its own through the libsys sysfs owner helper; that endpoint joins
the select set of the vt's loop, which drains it after every poll.

**`/sys/tty`.** Through the same owner endpoint vt describes its slot table
([sysfs](40-sysfs.md), "vt's `tty/`"; `src/services/vt/vt_sysfs.c`): the
visible and serial-bound slots, and per slot its kind, text geometry (none
on the GUI slot), line
discipline mode, its reader's pid and, for a pseudo slot, its master's pid,
which vt records at `VT_PTY_OPEN_REQ` (`vt_slot_t.pty_owner_pid`). Every value
is rendered from the table when it is read. A pseudo slot's directory comes
with the slot's open and goes with its close, the `closed` hook of
`vt_slots_close_pseudo`.

---

### Trace Events

`vt_trace_mark(event, arg0, arg1)` calls `wasmos_debug_mark` in a
`WASMOS_TRACE` build only. Under WARP that host call is a no-op stub, so no
marker reaches the kernel log. The tag is
`event << 24 | (arg0 & 0xFFF) << 12 | (arg1 & 0xFFF)`.

| Event                      | Value | Meaning                                             |
|----------------------------|-------|-----------------------------------------------------|
| `VT_TRACE_SWITCH`          | 0xA1  | Slot switch completed; arg0=new_slot, arg1=generation |
| `VT_TRACE_WRITER_OK`       | 0xA2  | Writer registered; arg0=slot, arg1=ep               |
| `VT_TRACE_WRITER_CONFLICT` | 0xA3  | Writer conflict resolved; arg0=slot, arg1=ep        |

0xA4 and 0xA5 marked dropped `VT_IPC_WRITE_REQ` chunks and stay unused.

---

### Pseudo Slots *(Shipped — phase 6)*

A **pseudo slot** is a vt slot whose screen is a peer process rather than the
framebuffer or the serial line. It exists so that a program which is not the
vt — a terminal window in the compositor, or a remote shell over the
network (#436) — can host an ordinary `cli.wap` with no change to the shell or to
anything the shell starts. That peer is the slot's **master**. The protocol
names no compositor concept: a master is any IPC peer.

#### Why the shell stays on a slot

A shell is bound to its slot in four places, none of which names a
destination, so a slot is the only thing that can host it unchanged:

1. **Output:** `wasmos_console_write` publishes into the console ring tagged with
   the caller's controlling slot (doc 17).
2. **Input:** the shell drains its slot with `VT_IPC_READ_REQ` after
   `VT_IPC_INPUT_NOTIFY`; line discipline and echo run in the vt.
3. **Inheritance:** a child inherits `process_t.ctty`, so a program run from the
   shell prints into the same session.
4. **Writer registration:** `VT_IPC_REGISTER_WRITER` marks the slot as having
   a shell.

The vt keeps the slot's line discipline and input history, as for a text slot,
and nothing of its screen: it passes the slot's output on to the master as
bytes, unparsed, and the master runs the terminal emulator, the screen and the
scrollback. There is one ANSI implementation in the system, libterm.wlp; the
vt runs it for the text slots and a master links the same library.

#### Slot kinds

| Kind     | Slots           | Rendered on        | Serial-bindable | Shell spawned by        | Lifetime          |
|----------|-----------------|--------------------|-----------------|-------------------------|-------------------|
| `GUI`    | `vt-0`          | compositor         | no              | —                       | boot              |
| `TEXT`   | `vt-1..vt-3`    | framebuffer        | yes             | vt (lazily) / `sysinit` | boot              |
| `PSEUDO` | allocated       | its master         | no              | its master              | open to close     |

- `VT_IPC_SWITCH_TTY` (and the switch hotkeys) refuse a `PSEUDO` slot with
  `vt.SWITCH_SLOT_PSEUDO`; `VT_IPC_BIND_SERIAL_REQ` refuses it with
  `vt.SERIAL_SLOT_PSEUDO`, as it refuses the GUI slot with `vt.SERIAL_SLOT_GUI`.
- The vt never spawns a shell onto a `PSEUDO` slot.
- A `PSEUDO` slot has no terminal and no cells in the vt; its window size is
  the one its master sets. A framebuffer `GEOMETRY_CHANGED` re-lays the `GUI`
  and `TEXT` slots only.

The kinds, the rules above and per-slot geometry are implemented in
`src/services/vt/vt_slots.c` (`vt_slot_kind_t`, `vt_slot_may_show`,
`vt_slot_may_bind_serial`, `vt_slot_wants_lazy_cli`, `vt_slot_regrid`,
`vt_slots_follow_framebuffer`; `tests/unit/test_vt_slots.c`), and `ctty` and
the console-ring slot are 32 bits wide.

#### Slot table and ids

Slots live in a growable table (`idtable_t`, doc 35). `vt-0..vt-3` are created
at init with their fixed ids; pseudo slots take ids allocated after them. The
table's id counter is monotonic and wraps only at 2^32, so a closed session's
id does not return in practice. This matters because a process outlives its
session when it ignores the hangup: it keeps its `ctty`, and its output must
not reach a later session. The vt drops a console-ring record whose slot is not
in the table; slot 0 stays the kernel log.

`process_t.ctty`, the console-ring record's slot field and the spawn-info `tty`
are therefore 32 bits wide. The record header is a 4-byte slot followed by up
to `VT_CONSOLE_RECORD_TEXT_MAX` bytes of text.

#### Protocol

```
master                                     vt                          shell (ctty = N)
  VT_PTY_OPEN ─────────────────────────▶ allocate slot N, owner = master
  acquire control buffer, lend READ
  acquire ring buffer, init ring, lend READ|WRITE
  create notification endpoint, grant vt
  VT_PTY_STREAM({N, ring, doorbell}) ──▶ map the ring; reply arg0 = vt's endpoint
  VT_PTY_WINSIZE({N, cols, rows}) ─────▶ set N's window size
  PROC_IPC_SPAWN_WATCHED(tty = N) ───────── (process manager) ─────────▶ REGISTER_WRITER(N)
  VT_PTY_INPUT({N, bytes}) ────────────▶ line discipline / echo ────▶ INPUT_NOTIFY
                                          ◀── ring record slot = N ── console_write
  ◀── ring bytes, doorbell rung ───────── ONLCR, write into the ring
  read the ring; vt waiting for room?
  ipc_notify(vt's endpoint) ───────────▶ write what it held back
                                          ◀── VT_IPC_GET_WINSIZE_REQ ─ (any program on N)
  VT_PTY_CLOSE(N) / master ends ───────▶ hang up N's reader and writer; unmap the ring; free N
```

The messages and their arguments (`abi/opcodes.yaml`; the descriptor layouts
are `src/libc/include/wasmos/vt_pty.h`). Every request after the open names its
descriptor in a buffer the master owns, so the argument words carry only where
it is (`arg0` = buffer, `arg1` = offset, `arg2` = size):

| Opcode | Value | Arguments | Reply |
|---|---|---|---|
| `VT_PTY_OPEN_REQ` | 0x709 | — | `arg0` = slot |
| `VT_PTY_INPUT_REQ` | 0x70C | a `vt_pty_input_t` and its bytes (lent READ) | `arg0` = bytes taken |
| `VT_PTY_CLOSE_REQ` | 0x70D | `arg0` = slot | `arg0` = slot |
| `VT_PTY_STREAM_REQ` | 0x70E | a `vt_pty_stream_t` (lent READ) | `arg0` = the vt's notification endpoint |
| `VT_PTY_WINSIZE_REQ` | 0x70F | a `vt_pty_winsize_t` (lent READ) | `arg0` = slot |
| `VT_IPC_GET_WINSIZE_REQ` | 0x710 | — (any process) | `arg0` = columns, `arg1` = rows of the sender's controlling slot |

`VT_PTY_ATTACH_REQ` (0x70A), `VT_PTY_FETCH_REQ` (0x70B) and `VT_PTY_DIRTY`
(0x785) are retired, their values reserved: the vt sends no grid. Failures
answer `VT_IPC_ERROR` with a vt-domain code: `PTY_NO_SLOT`, `PTY_NOT_OWNER`,
`PTY_NOT_PSEUDO`, `PTY_BAD_STREAM`, `PTY_BAD_WINSIZE`, `PTY_BAD_INPUT`,
`PTY_NOT_LENT`, `PTY_NOT_CTTY`, `NO_TTY_FOR_SOURCE` for a window-size query
from a process with no controlling slot or one on the GUI slot, or
`BAD_TTY_ID` for a slot that does not exist. The vt serves every `VT_PTY_*`
request with ownership, the per-master quota and the master's end
(`vt_slots_open_pseudo`, `vt_slots_pty_lookup`, `vt_slots_close_pseudo`,
`vt_slots_release_owner`, `vt_slots_pty_input`, `vt_slots_pty_stream`,
`vt_slots_pty_winsize`, `vt_slot_winsize` in `src/services/vt/vt_slots.c`;
the stream itself is `src/services/vt/vt_stream.c`).

- **Ownership.** The process that sent `VT_PTY_OPEN` owns the slot: the vt
  records the context that owns the request's source endpoint, which the kernel
  has verified belongs to the sender (doc 09), so a master may use any of its
  endpoints. Every other `VT_PTY_*` request for it from another process is
  refused with `PTY_NOT_OWNER`, so one program cannot type into another's
  session. One master holds at most `VT_PTY_PER_OWNER_MAX` pseudo slots, and
  the vt at most `VT_PTY_SLOTS_MAX`; past either `VT_PTY_OPEN` fails with
  `PTY_NO_SLOT`. The master's end reaches the vt as `WASMOS_IPC_HANGUP` (doc
  09, "Peer Hangup") -- owed to the vt because the master sent it
  `VT_PTY_OPEN` -- and closes every pseudo slot that context owns, as
  `VT_PTY_CLOSE` does.
- **Reader and writer.** A pseudo slot's reader takes the master's input, and
  its writer may change the slot's input mode and attributes, so only a
  process the slot controls -- one whose kernel-recorded controlling slot
  (`process_t.ctty`, set at spawn) is that slot -- may claim either role. The
  vt asks the kernel (`console_ctty_of`, which only the console ring's owner
  may call) when a process first claims the reader, and at every writer
  registration; any other process is refused with `PTY_NOT_CTTY`. A shell the
  master spawned pinned to the slot passes, as do the programs it starts,
  which inherit its slot. The fixed slots keep a first-come reader and a
  writer any process may replace (`vt_slot_claim_reader`,
  `vt_slot_register_writer`).
- **Whose buffer.** The vt holds a grant on every master's buffers, so being
  able to read or write a buffer says nothing about who named it. Before it
  touches a buffer a request names, the vt asks the kernel whether that
  buffer's grant came from the requester with the rights the request uses
  (`xfer_buffer_lent_by`): READ for every descriptor, READ and WRITE for the
  ring `VT_PTY_STREAM` names. A descriptor buffer lent by another context, or
  without READ, fails with `PTY_NOT_LENT`; a ring buffer lent by another
  context, or without READ and WRITE, fails with `PTY_BAD_STREAM`. So one
  master cannot have the vt read another's input or write into another's
  ring.
- **Output stream.** The master is the client of every `VT_PTY_*` exchange, so
  it owns the ring (doc 12, "The object / owner / borrow model"): it acquires
  a transfer buffer, initialises a byte ring in it as the consumer
  (`wasmos/ringbuf.h`: a 64-byte header and a power-of-two data region of
  `VT_PTY_RING_MIN_BYTES` to `VT_PTY_RING_MAX_BYTES` bytes in all), lends it
  to the vt READ and WRITE, and grants the vt a notification endpoint of its
  own (`ipc_notify_grant`, doc 09). `VT_PTY_STREAM` names the ring's buffer,
  its size and that endpoint; the vt maps the borrow into its memory for the
  slot's life, attaches to the ring as its producer and replies with its own
  notification endpoint, which it grants the master once the stream is
  attached, before the reply. `PTY_BAD_STREAM` answers, and the slot keeps
  any earlier stream, for:
  - a descriptor of another version, or a ring that is not initialised at the
    size it states;
  - a ring buffer larger than its ring: the vt maps the buffer's whole object
    and never gets that range of its memory back, so the object may hold the
    ring and no more than the rest of its last page (`VT_PTY_PAGE_BYTES`,
    `vt_pty_ring_object_fits`) -- a buffer acquired for the ring alone;
  - a ring another slot streams into: a borrower holds one borrow per buffer,
    so two slots would share one window, and one ring serves one stream;
  - a doorbell that is not a notification endpoint the master owns
    (`ipc_endpoint_owner`), the vt's own included, or one the vt cannot ring;
  - a vt whose own notification endpoint could not be set up, or whose grant
    of it to the master fails; a failed grant leaves the stream attached, and
    its output waits in the backlog until the master streams again or closes
    the slot.

  A second `VT_PTY_STREAM` replaces the first, and the vt unmaps the earlier
  ring; closing the slot unmaps its ring. No ring stays mapped that no stream
  uses. Everything a program on the slot prints, and the slot's echo, is
  written into the ring with every `\n` as `\r\n` (ONLCR), and the vt rings
  the master's endpoint after every write that put bytes in: a doorbell
  coalesces, so a master that drains the ring on each ring loses nothing and
  is never sent one message per byte. `VT_IPC_SET_ATTR_REQ` on a pseudo slot
  puts the SGR into the stream. This is the ring and doorbell a socket's
  receive path uses (doc 22), not a completion channel (doc 33): the slot's
  output is a byte stream with no request to complete.
- **Backpressure.** Output never blocks the vt and is never dropped silently.
  What does not fit in the ring waits in the slot's backlog in the vt, up to
  `VT_PTY_BACKLOG_MAX` bytes, and the vt arms the ring's wait for room
  (`wasmos_ringbuf_arm_space`). A master that reads and finds the wait armed
  (`wasmos_ringbuf_space_waiter`) rings the vt's endpoint, and the vt moves
  the backlog into the ring. Past the backlog the vt drops output and, once
  the backlog has drained, writes one line into the stream that says how many
  bytes of the program's output it dropped, counted before ONLCR
  (`[vt: <n> bytes of output dropped]`), and raises the ring's
  `WASMOS_RINGBUF_FLAG_OVERFLOW_DROPPED` flag -- at the attach for a loss
  before the ring was attached; output arriving before that line is queued is
  dropped too, so the line marks the one gap.
  The kernel console ring does not hold back a writing program (TODO #1206:
  a per-slot flow control that stalls the writer instead of dropping its
  output past the backlog).
- **Window size.** The window size is a property of the slot, held in its tty
  (`vt_tty_t.cols`/`rows`, `vt_slot_winsize`). A pseudo slot opens at the
  default size; its master sets it with `VT_PTY_WINSIZE` (`PTY_BAD_WINSIZE`
  for 0 or past `VT_PTY_MAX_COLS` x `VT_PTY_MAX_ROWS`) whenever its screen
  changes. Any process asks for its controlling slot's size with
  `VT_IPC_GET_WINSIZE_REQ`, a text slot's included. Nothing tells a program
  that the size changed (TODO #425: a resize notification, SIGWINCH's
  counterpart); a program that lays out to it asks again.
- **Input.** `VT_PTY_INPUT` feeds slot N's input queue through the path serial
  input takes, so canonical mode, echo and history behave as on a text slot:
  every slot's input goes through one line discipline,
  `src/services/vt/vt_ldisc.c`. One request feeds at most `VT_PTY_INPUT_MAX`
  (256) bytes, one input queue, so a master cannot hold the vt; the reply's
  `arg0` says how many were taken and the master sends the rest again. A
  request is taken whole or not at all: the vt reads the bytes it takes before
  feeding any of them, so a request that fails typed nothing and is safe to
  resend. A descriptor whose bytes do not fit the size it was sent with, or a
  buffer the vt cannot read, fails with `PTY_BAD_INPUT`. The master's
  terminal answers a program's queries (device attributes, a cursor position
  report) as master input too, so they pass through the line discipline, with
  echo and line editing in canonical mode, as xterm's answers pass through a
  Unix pty's; a program that queries switches its slot to raw mode first. A
  text slot's terminal is the vt's own, and its answers enter the input queue
  past the line discipline (`vt_term_reply`).
- **Spawning.** The master starts the shell with `PROC_IPC_SPAWN_WATCHED`
  (doc 09, "Watched Spawn"): the descriptor's `tty` pins the shell to slot N and
  the master learns of its end from `PROC_IPC_CHILD_EXITED`. The process manager
  refuses a pin to a pseudo slot the requester does not own
  (`proc_spawn.TTY_NOT_OWNED`) without asking the vt at all: when the vt opens a
  pseudo slot it records the owner in the kernel with the host call
  `console_pty_owner_set`, which only the console ring's owner may use, before
  it replies to the master, and it forgets the slot on every close. The process
  manager reads that record (`src/kernel/pty_registry.c`). A pin to a slot past
  the fixed ones that has no record -- not opened yet, or closed -- is refused,
  so a spawner cannot claim the next slot number before its master opens it.
  The records end with the vt's console ring.
- **Close.** `VT_PTY_CLOSE` frees the slot at once, then hangs up its reader
  and writer: each gets one last `VT_IPC_INPUT_NOTIFY`, its `VT_IPC_READ_REQ`
  for the slot fails with `BAD_TTY_ID`, and the shell exits. The vt unmaps the
  ring and drops the backlog. A process the session started keeps running; its
  output names a slot the table no longer holds and is dropped.

The first master is the graphical terminal (`terminal`, `src/utils/terminal/`;
doc 20, "Graphical terminal"), a libui application that runs libterm over the
stream and draws its cells in the monospaced font inside a compositor window.
`examples/c/pty_stream_probe` is a test master that drains a small ring
slowly (`tests/test_pty_stream.py`).

---

### Structural Invariants

1. **The framebuffer has a single owner per frame.** Either the compositor
   (vt-0) or the VT's text render of one vt-x draws the framebuffer, never both.
   The overlay lock (`FBTEXT_IPC_GFX_OVERLAY_REQ`) enforces the handoff. *(phase 5)*
2. **vt-0 has no text-input queue.** Keyboard input to vt-0 is forwarded to the
   compositor; serial cannot bind to vt-0.
3. **Serial is bound to exactly one slot** (`g_serial_tty`, default 1), and that
   slot's output — and nothing else — goes to serial even when it is not
   visible. The vt is the only writer of COM1 while its console ring is
   registered, apart from the kernel's unlocked output (panic, NMI, stall
   diagnostics). *(phase 5)*
4. **Panic bypasses the VT.** Panic/fault output writes COM1 and the framebuffer
   directly, unlocked, because the kernel may be in an illegal state.
5. **The framebuffer's text-cell operations are private to `vt`.** Everything else prints
   with `wasmos_console_write`, which reaches the vt through the console ring.
6. **g_switch_barrier serializes switches**, and the generation counter numbers
   them for `VT_IPC_GET_ACTIVE_TTY`/`VT_IPC_SWITCH_TTY` replies.
7. **A log line never splits a writer's line.** The per-slot merge emits the
   kernel log a whole line at a time and repaints an interrupted line after it.
   *(phase 5)*
8. **Input is push, then pull-to-drain.** `VT_IPC_INPUT_NOTIFY` wakes the reader;
   `VT_IPC_READ_REQ` drains. The VT never blocks a reader inside a read. *(phase 2)*

---

### Rollout

| Phase | Scope                                                        | Status   |
|-------|--------------------------------------------------------------|----------|
| 0     | Idle spin fixes (init/cli/font/fbpci) — CPU/mouse relief     | Shipped  |
| 1     | Serial IRQ4 → `VT_IPC_SERIAL_INPUT_REQ` → serial-bound slot  | Shipped  |
| 2     | Push input (`VT_IPC_INPUT_NOTIFY`); event-driven CLI         | Shipped  |
| 3     | Single keyboard decoder in VT (loadable `.kmap` layouts); compositor consumes `VT_IPC_KEY_FORWARD`; enriched `GFX_EVENT_KEY` (scancode) | Shipped  |
| 4     | klog into vt-1 via VT-owned xfer-buffer SPSC ring (additive; drained on each VT wake). FB→blit-surface retirement deferred to phase 5 | Shipped  |
| 5a    | tty-switch grid-blit (`FBTEXT_IPC_BLIT_ATTACH`/`GRID`) + VT-driven framebuffer ownership (`VT_IPC_VIS_NOTIFY`) — the `vt_switch_tty` overlay-wedge fix | Shipped  |
| 5b    | Default visible vt-1; framebuffer console-ring drain retired (both drivers); klog doorbell | Shipped  |
| 5c    | Serial-bound selector (`VT_IPC_BIND_SERIAL_REQ`, `tty -s N`) | Shipped  |
| 5d    | Lazy per-slot CLI spawn, pinned to its slot (console slot still from `sysinit.rc`) | Shipped  |
| 5e    | Per-process controlling slot; all console output through the slot-tagged console ring; vt owns COM1 (`serial_owner_write`); line merge; `VT_IPC_WRITE_REQ` and vt-1's log-mirror rules retired | Shipped  |
| 6     | Pseudo slots: growable slot table, slot kinds, per-slot geometry, 32-bit `ctty`, `VT_PTY_*` master protocol, per-slot history, graphical terminal | Shipped  |
| 7     | libterm.wlp (libtsm) as every slot's terminal emulator; the vt's own parser and cell code retired; ONLCR; whole-grid repaint per output batch (#834 step 1) | Shipped  |
| 8     | Pseudo slots as byte streams into a master-owned ring with doorbells; the slot's window size and `VT_IPC_GET_WINSIZE_REQ`; the graphical terminal on libterm; the grid protocol retired (#834 step 2) | Shipped  |

Keymap layouts are data files generated from XKB (every layout and variant
in `scripts/system/keymaps/`, the switched-on ones installed under
`/wasmos/system/keymaps/`; "Keymap files"), selected at boot and switched at
run time by the vt ("Keyboard Layouts").  The VT holds the only scancode
decoder in the system; no other component carries a keymap.

### Deferred

- Stalling a pseudo slot's writer instead of dropping its output past the
  backlog (#1206).
- A wake for a repaint whose blit could not be sent (#1220).
- Dim and strike text: libtsm drops SGR 2 and 9, though the cell bits and
  both renderers draw them (#1218).
- An italic glyph face, and a bold face in the graphical terminal: the
  text console has regular and bold faces, the graphical terminal a
  regular face only; both select a face per glyph style and fall back (doc
  20, "Cell Rendering").
- Telling a slot's reader that its window size changed (#425); the query
  exists.
- A remote-shell master on pseudo slots (#436).
