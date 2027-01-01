## Graphics, Framebuffer, and Compositor

> **Documentation status: Implemented reference.** Everything described here is
> implemented, except the items marked "not yet dispatched" or "Not modelled
> yet" and those an open issue is cited for.

This document describes the implemented graphics stack: component topology,
IPC opcode contracts, compositor internals, font service, and the libui toolkit.

---

### Component Topology

```
app (WASM) ──GFX IPC (0x200–0x2FF)──► gfx-compositor (native Zig)
                                            │
                                 FBTEXT IPC (0x600–0x6FF)
                                            │
                                    framebuffer driver
                                   (fbpci, fbramfb or framebuffer)
                                            │
                                    kernel native driver ABI
                                    (wasmos_driver_api_t)

gfx-compositor ──DISPLAY IPC (0x1100–0x11FF)──► display presenter ("display")
framebuffer    ──DISPLAY IPC──────────────────► (virtio_gpu; only where the
                                                 scanout must be flushed)

gfx-compositor ──FONT IPC (0xA00–0xAFF)───► font-service (native Zig)
gfx-compositor ◄─VT_IPC_KEY_FORWARD (0x782)── vt service (vt-0 key sink)
gfx-compositor ──MOUSE IPC────────────────► mouse driver (subscription)
```

Registered endpoint names: `gfx` (compositor), `font` (font service).
Both services are native ELF binaries using `wasmos_driver_api_t`, built for
the ring-3 loader: each runs in user mode and reaches the kernel through the
native system calls
([Ring 3 Isolation](11-ring3-isolation-and-separation.md), "Native Service
Isolation").

Service manifests (`linker.metadata`):

| Field                  | gfx-compositor | font-service |
|------------------------|----------------|--------------|
| kind                   | service        | service      |
| entry                  | initialize     | initialize   |
| native                 | true           | true         |
| stack_pages            | 16             | 16           |
| heap_pages             | 16             | 16           |
| [deps] needs           | -              | fs.vfs       |
| [deps] wants           | fb, vt, mouse, font | -       |
| [deps] provides        | gfx            | font         |
| capabilities           | ipc.basic, mmio.map | ipc.basic |

---

### ABI Constants

Defined in `src/libc/include/wasmos/gfx_ipc.h` and
`src/drivers/include/wasmos_driver_abi.h`:

```c
FB_IPC_ABI_MAGIC   = 0x46424950u   /* 'FBIP' */
FB_IPC_ABI_VERSION = 1u

GFX_IPC_ABI_MAGIC   = 0x47465850u  /* 'GFXP' */
GFX_IPC_ABI_VERSION = 2u
```

Validation helper (`gfx_ipc.h`):
```c
// gfx_ipc_header_pack(version, opcode) → arg3 in CREATE_WINDOW request
// gfx_ipc_header_valid(magic, ver_opcode) → 1 if magic and version match
```

---

### FBTEXT IPC (0x600–0x6FF)

These opcodes are used by the VT service and the compositor to control the
framebuffer text/graphics plane. Every framebuffer driver variant runs the same
server (`src/drivers/gpu/framebuffer/fbtext_server.c`) and differs only in how it
reprograms its adapter, if it can: `framebuffer` (UEFI GOP, x86_64 and any
firmware framebuffer) cannot, `fbpci` (`src/drivers/gpu/bochs`, x86_64 Bochs/QEMU VBE, bound to
the PCI VGA function) writes the BGA ports, and `fbramfb` (`src/drivers/gpu/ramfb`, aarch64,
QEMU ramfb, bound to the fw_cfg device QEMU0002) rewrites the fw_cfg file
`etc/ramfb` through fw_cfg DMA.

#### Opcodes

| Opcode                          | Value | Args / Reply                                      |
|---------------------------------|-------|---------------------------------------------------|
| `FBTEXT_IPC_CELL_WRITE_REQ`     | 0x600 | retired; value reserved                           |
| `FBTEXT_IPC_CURSOR_SET_REQ`     | 0x601 | arg0=col arg1=row                                 |
| `FBTEXT_IPC_SCROLL_REQ`         | 0x602 | arg0=n_rows                                       |
| `FBTEXT_IPC_CLEAR_REQ`          | 0x603 | (no args)                                         |
| `FBTEXT_IPC_CONSOLE_MODE_REQ`   | 0x604 | retired; answered `GFX.UNSUPPORTED_REQUEST`       |
| `FBTEXT_IPC_GEOMETRY_REQ`       | 0x605 | reply: arg0=cols arg1=rows                        |
| `FBTEXT_IPC_GFX_OVERLAY_REQ`    | 0x606 | arg0: 0=unlock, 1=lock                            |
| `FBTEXT_IPC_QUERY_CAPS_REQ`     | 0x607 | reply: arg0=FBTEXT_CAP_* bitmask arg1=mode count  |
| `FBTEXT_IPC_QUERY_MODES_REQ`    | 0x608 | req: arg0=index; reply: arg0=w arg1=h arg2=stride |
| `FBTEXT_IPC_SET_RESOLUTION_REQ` | 0x609 | req: arg0=w arg1=h                                |
| `FBTEXT_IPC_BLIT_ATTACH_REQ`    | 0x60A | arg0=buffer_id arg1=borrow_id arg2=cols arg3=rows |
| `FBTEXT_IPC_BLIT_GRID_REQ`      | 0x60B | arg0=cols arg1=rows (from the attached buffer); `GFX.INVALID` past the buffer lent |
| `FBTEXT_IPC_GEOMETRY_CHANGED`   | 0x60C | notify to the blit client: arg0=cols arg1=rows    |
| `FBTEXT_IPC_PRESENTER_REQ`      | 0x60D | no args; the sender must be bound to `display`    |
| `FBTEXT_IPC_RESP`               | 0x680 | success reply                                     |
| `FBTEXT_IPC_ERROR`              | 0x6FF | error reply                                       |

Capability flags (`FBTEXT_CAP_*`, `wasmos_driver_abi.h`):
```c
FBTEXT_CAP_SET_RESOLUTION = 1u << 0
FBTEXT_CAP_QUERY_MODES    = 1u << 1
```

Cells reach the server only through the grid blit: the client lends a buffer of
16-byte cells (`fbtext_blit_cell_t`, "Cell Rendering") READ, attaches it once
per bind, and names the rows and columns to draw per repaint. The server reads
no further than the size of the borrow (`xfer_buffer_borrowed_size`), so a grid
larger than the buffer lent is refused, not read past. It holds one grid
mapping at a time, since each counts against its `ND_BORROW_PER_OWNER_MAX`
borrowed mappings: a new attach unmaps the grid it supersedes, an attach it
cannot map is answered `FBTEXT_IPC_ERROR` (`gfx.INVALID`) and leaves the
current grid attached, and the attaching endpoint's `WASMOS_IPC_HANGUP` unmaps
its grid.

#### Cell Rendering

`wasmos/term_cell.h` (`src/drivers/include/wasmos/`, staged into the SDK) is the
one cell every text renderer draws: libterm writes it, the vt keeps its slot
grids in it and blits it, the FBTEXT server (`render.c`) and the graphical
terminal (`src/utils/terminal/grid.zig`, checked against `libterm.zig` at
compile time) draw it.

```c
typedef struct {
    uint32_t ch;   /* code point; 0 = blank */
    uint32_t fg;   /* colour word */
    uint32_t bg;   /* colour word */
    uint16_t attr; /* WASMOS_TERM_ATTR_* */
    uint16_t pad;
} wasmos_term_cell_t; /* 16 bytes */
```

A colour word carries its tag in bits 31..24:

| Tag                         | Value        | Meaning                                    |
|-----------------------------|--------------|--------------------------------------------|
| `WASMOS_TERM_COLOR_DEFAULT` | `0x00000000` | the renderer's default for the field (fg or bg); a zeroed cell is a blank in the defaults |
| `WASMOS_TERM_COLOR_PALETTE` | `0x01000000` | base-16 colour, index 0..15 in bits 3..0, ANSI order (1 red, 4 blue, 8..15 bright) |
| `WASMOS_TERM_COLOR_RGB`     | `0x02000000` | direct colour `0xRRGGBB` in bits 23..0      |

Any other tag draws as the field's default. The palette and the defaults are
the renderer's theme: the FBTEXT server and the graphical terminal both draw
the VGA text colours, white on black. A theme restyles exactly those 18
colours; a direct colour is drawn as it is.

`attr` bits: `BOLD` 0x1, `DIM` 0x2, `ITALIC` 0x4, `UNDERLINE` 0x8, `BLINK`
0x10, `INVERSE` 0x20, `STRIKE` 0x40, `WIDE_LEFT` 0x80 (the left half of a
two-column character, holding it), `WIDE_RIGHT` 0x100 (its right half, blank).
A two-column character in the last column has no column for its right half and
is a blank cell in its colours, with neither bit, so no renderer draws past the
grid.

A renderer draws a cell in this order:

1. Resolve `fg` and `bg` against its theme; with `BOLD`, a palette foreground
   0..7 is drawn as 8..15 (a direct or default foreground is unchanged).
2. `INVERSE` swaps the two colours.
3. `DIM` draws the foreground halfway (per channel) to the background.
4. The glyph is drawn in the foreground on the background; `UNDERLINE` and
   `STRIKE` draw a line across the whole cell in the foreground -- the
   underline just below the baseline, the strike through the middle of the
   lower case (the rows of `_` and `-` in the FBTEXT server's faces).
5. `BLINK` is drawn steady.

**Faces.** A glyph is chosen by its code point and its style,
`wasmos_term_cell_style(attr)`: regular, bold, italic or bold italic, from the
`BOLD` and `ITALIC` bits. Each renderer holds one face per style and draws a
style it has none for in the face of that style without italic -- bold italic
as bold, italic as regular. The FBTEXT renderer's faces are 8x16 bitmaps
derived from Terminus Font 4.49.1 (`font_console16.h`: ter-u16n and ter-u16b
converted to C tables, SIL OFL 1.1; a Modified Version that does not carry the
font's Reserved Font Name): about 1350 code points -- Latin with its
extensions, Greek, Cyrillic, box drawing, block elements and common symbols --
in a regular and a bold face, `render.c`'s `g_faces[]`. Both faces share one
sorted code-point table that `fbtext_glyph` binary-searches; a code point the
font has no glyph for is drawn as the face's U+FFFD box, a control character or
an empty cell as a space. An italic face is one more table and one `g_faces[]`
entry; it changes neither the cell nor any protocol.
`scripts/gen_console_font.py` generates the headers from the release's BDF
files (downloaded, sha256-checked, not vendored; `--check` compares the
checked-in files), the kernel's panic screen keeps printable ASCII of the
regular face (`font_8x16.h`), and the licence -- the release's copyright and
OFL text -- is installed as `/wasmos/system/licenses/OFL-console-font.txt`.
The graphical terminal's `STYLE_FONTS` holds a font id per style; it has only
a regular face, so bold shows there as the bright colour and italic as upright
text.

#### Display Presenter

On most machines the framebuffer IS the scanout: a pixel stored is a pixel
shown (bochs VBE, ramfb, a GOP framebuffer). A virtio GPU is different. Its
firmware GOP is blit-only, so the boot loader allocates the framebuffer itself
([04-boot-and-handoff.md](04-boot-and-handoff.md)), and the device shows it only
after it has been copied to a host resource and flushed. That is the
presenter's job, and the presenter announces itself rather than being assumed:

- `virtio_gpu` creates one 2D resource the size of the framebuffer
  (`B8G8R8X8`, the little-endian `0x00RRGGBB` every writer stores), attaches
  the framebuffer's physical pages as its backing, binds it to scanout 0, and
  registers `display`. The scanout belongs to the kernel, so a restarted driver
  attaches the same pages again, at the geometry the kernel's framebuffer
  info holds then -- a runtime mode set before the restart included.
- A writer reports what it drew with `DISPLAY_IPC_FLUSH_REQ`: a
  `wasmos_display_flush_desc_t` of up to 16 rects in a transfer buffer the
  WRITER owns and has lent `display` READ. The writer keeps one flush in flight
  and accumulates damage until its answer arrives, so it never rewrites a buffer
  the presenter may still read. The presenter clips the rects to the scanout and
  presents their bounding box with one `TRANSFER_TO_HOST_2D` and one
  `RESOURCE_FLUSH`; the control queue runs in order, so the flush shows what the
  transfer copied.
- The compositor watches `display` and reports every composed region. The
  FBTEXT server has no service watch; the presenter tells it instead
  (`FBTEXT_IPC_PRESENTER_REQ`, sent on every bind of `fb`), and it reports each
  scroll, clear, grid blit and mode set from then on. IPC authenticates
  an endpoint, not its authority, so the server accepts a presenter only after
  the service registry confirms that the sender is the endpoint bound to
  `display` (`SVC_IPC_LOOKUP_REQ`, answered asynchronously in its loop).
- A writer takes an answer only from the presenter it sent to and only for the
  request in flight, so neither another sender nor a late answer to an earlier
  flush frees a descriptor the presenter may still read. The presenter keeps an
  answer the writer's queue refused and retries it after every loop poll.
- Whatever no writer reports -- the kernel's console before user space, the
  early-log replay before the presenter attached -- is caught by a full present
  on every loop tick (250 ms) that finds the control queue idle.

Where there is no presenter, nothing registers `display`, no writer sends a
flush, and nothing changes.

The presenter also changes the scanout's geometry for the FBTEXT server, which
has no adapter of its own to program there (see Runtime Mode Setting):
`DISPLAY_IPC_SET_MODE_REQ` carries a `wasmos_display_mode_desc_t` (width,
height, stride in pixels) in the server's descriptor buffer, and only the
endpoint bound to `fb` may send it. `virtio_gpu` creates a resource under a
fresh id, spanning the whole stride (the device derives its row pitch from the
resource width), over the same scanout pages, binds scanout 0 to its visible
width, then releases the old one -- an id the device refused to release is
never created again -- each command issued from the previous one's completion,
so the old resource stays shown until the new one is. Presents are declined
meanwhile and flushes wait in the presenter's queue; they present at the new
geometry. A failure before `SET_SCANOUT` releases the new resource and leaves
the old geometry shown. The answer (`DISPLAY_IPC_RESP`, or `DISPLAY_IPC_ERROR`
with `display.MODE_TOO_LARGE`, `display.MODE_BUSY`, `display.NOT_FRAMEBUFFER`)
arrives once the scanout shows the result.

#### Backend Selection

Several framebuffer drivers can be spawned on one machine -- the ramfb driver is
matched on fw_cfg, which every QEMU virt machine has, whatever its display.
A backend's `init` runs before the server maps or draws on the framebuffer, and
returns `FBTEXT_BACKEND_DECLINED` when the framebuffer is not its adapter's
(ramfb: fw_cfg lists no `etc/ramfb`). The driver then exits with status 0, which
the device manager reads as a declined device and does not retry
([16-device-manager-and-bus-enumeration.md](16-device-manager-and-bus-enumeration.md)),
so a declining driver never touches the pixels of the driver that owns them.

#### Driver Variant Differences

| Opcode         | `fbpci`, `fbramfb`, or any variant with a presenter | `framebuffer` (UEFI), no presenter |
|----------------|-------------------------------------------------------|----------------------|
| QUERY_CAPS     | `FBTEXT_CAP_SET_RESOLUTION \| FBTEXT_CAP_QUERY_MODES` | 0 (no caps)          |
| QUERY_MODES    | returns mode list                                     | `FBTEXT_IPC_ERROR`   |
| SET_RESOLUTION | applies mode switch, reborrow                         | `FBTEXT_IPC_ERROR`   |

#### Runtime Mode Setting

A runtime mode reuses the firmware framebuffer's memory: the kernel maps the
physical range the bootloader captured and nothing enlarges it, so the modes a
driver offers are the server's fixed list (`g_modes`: 640x480, 800x600, 1024x768,
1152x864, 1280x720, 1280x800, 1280x1024, 1366x768, 1440x900, 1600x900) filtered to those whose framebuffer
(width x height x 4 bytes, stride = width) fits it. The range is the GOP's
`FrameBufferSize`, which may exceed the boot mode (edk2's ramfb allocates for
1024x768); on a blit-only GOP the loader allocates the range itself and sizes it
for the larger of the boot mode and the largest listed mode (1600x900). The bootloader picks the boot mode itself: 1280x800 when the GOP
offers it, otherwise the largest direct 32-bit mode within 1280x800 --
x86_64's OVMF already boots at 1280x800, edk2's ramfb at 800x600 although it
offers 1024x768. The server asks the adapter through its backend (`set_mode`) and answers at
once; a server without one but with a presenter asks the presenter
(`DISPLAY_IPC_SET_MODE_REQ`) and defers the answer until the presenter's
arrives, refusing a second SET_RESOLUTION meanwhile (`gfx.MODE_SET_BUSY`). The deferred
answer is retried from the loop when the requester's queue refuses it: the
compositor remaps the new geometry only once it arrives.
A SET_RESOLUTION the adapter
accepts is reported to the kernel with the native API's
`framebuffer_set_geometry`, which only the registered framebuffer driver may
call and which refuses a geometry that does not fit
(`framebuffer.GEOMETRY_TOO_LARGE`). The compositor's `GFX_IPC_SET_DISPLAY_MODE`
then remaps from the kernel's framebuffer info, so the compositor, the panic
writer and the scanout agree on the geometry. The driver also sends
`FBTEXT_IPC_GEOMETRY_CHANGED` to the endpoint that attached the blit grid,
again from its loop for as long as that endpoint's queue refuses it, and
`vt` re-lays its text slots out for the new grid
([19-virtual-terminal.md](19-virtual-terminal.md)).

#### GFX Overlay Lock

`FBTEXT_IPC_GFX_OVERLAY_REQ` sets `g_gfx_overlay_lock` in the shared
server (`fbtext_server.c`). While locked, `CURSOR_SET`, `SCROLL`, `CLEAR` and
`BLIT_GRID` requests change nothing. The compositor locks the overlay **once**, at startup,
when the first window presents (`active_presented_window_count() > 0`,
`sync_console_mode_for_windows` → `try_switch_to_gfx_tty`). After that the VT
owns the handoff: it drives `g_overlay_locked` from `VT_IPC_VIS_NOTIFY`
(locked while vt-0 is visible, released when a text slot is shown), taken only
from the bound vt. The compositor answers a hide with `VT_IPC_VIS_RELEASED`
once it has stopped drawing, and the vt repaints its text slot over any frame
composed before the notify arrived
([19-virtual-terminal.md](19-virtual-terminal.md), "Framebuffer ownership"). The
compositor does not unlock when the window count returns to zero.
An FBTEXT server clears the whole framebuffer and replays the early log before
it binds `fb`, and starts unlocked; when `fb` binds while vt-0 is visible, the
compositor locks the overlay again and repaints the whole screen, since that
clear may follow the last window's repaint.

---

### GFX IPC (0x0200–0x02FF)

App-facing compositor interface. Defined in
`src/libc/include/wasmos/gfx_ipc.h`.

#### Opcodes and Argument Contracts

| Opcode                          | Value  | Request args                                                                                   | Reply args                                            |
|---------------------------------|--------|------------------------------------------------------------------------------------------------|-------------------------------------------------------|
| `GFX_IPC_CREATE_WINDOW`         | 0x0200 | arg0=content_width arg1=content_height arg2=GFX_IPC_ABI_MAGIC arg3=header_pack(version,opcode) | arg1=window_id arg2=content_width arg3=content_height |
| `GFX_IPC_DESTROY_WINDOW`        | 0x0201 | arg0=window_id                                                                                 | —                                                     |
| `GFX_IPC_RESIZE_WINDOW`         | 0x0202 | arg0=window_id arg1=content_width arg2=content_height                                          | arg1=content_width arg2=content_height                |
| `GFX_IPC_SUBMIT_COMMANDS`       | 0x0204 | (not yet dispatched)                                                                           | —                                                     |
| `GFX_IPC_PRESENT_WINDOW`        | 0x0205 | arg0=window_id arg1=buffer_id arg2=damage_count arg3=damage byte offset in the surface                           | —                                                     |
| `GFX_IPC_EVENTS_PENDING`       | 0x021C | server→client notify, no arguments: the receiving endpoint has events queued; sent once until the endpoint has fetched its queue empty ("Event Delivery") | — |
| `GFX_IPC_FETCH_EVENTS`          | 0x021D | arg0=buffer_id arg1=byte offset arg2=byte size; the CLIENT owns the transfer buffer and lends it WRITE; the compositor writes `gfx_event_record_t` records of the caller's queue, oldest first | arg1=records written arg2=records still queued |
| `GFX_IPC_GET_WINDOW_POSITION`  | 0x021E | arg0=window_id (the caller's; another process's is refused `GFX.PERMISSION`) | arg1=x arg2=y: the screen position of the content's top-left pixel, the origin of the window's pointer coordinates |
| `GFX_IPC_SET_DISPLAY_MODE`      | 0x0208 | arg0=width arg1=height                                                                         | arg1=width arg2=height arg3=stride (pixels)           |
| `GFX_IPC_LIST_WINDOWS`          | 0x0209 | arg0=index (0-based)                                                                           | arg1=window_id(0=end) arg2=owner_endpoint arg3=total  |
| `GFX_IPC_FOCUS_WINDOW`          | 0x020A | arg0=window_id                                                                                 | —                                                     |
| `GFX_IPC_SET_WINDOW_FLAGS`      | 0x020B | arg0=window_id arg1=flags (GFX_WINDOW_FLAG_*)                                                   | —                                                     |
| `GFX_IPC_GET_DISPLAY_INFO`      | 0x020C | —                                                                                              | arg1=width arg2=height                                |
| `GFX_IPC_MOVE_WINDOW`           | 0x020D | arg0=window_id arg1=x arg2=y                                                                    | —                                                     |
| `GFX_IPC_SET_WINDOW_TITLE`      | 0x020E | arg0=window_id arg1=buffer_id arg2=borrow_id arg3=title_len (owner only); the CLIENT owns the transfer buffer and lends it READ                                 | —                                                     |
| `GFX_IPC_GET_WINDOW_TITLE`      | 0x020F | arg0=window_id arg1=buffer_id arg2=borrow_id arg3=max_len; the CLIENT owns the transfer buffer and lends it WRITE | arg1=bytes written |
| `GFX_IPC_GET_SURFACE_SPEC`      | 0x0210 | arg0=window_id; replies the constraints a surface must meet and allocates nothing | arg1=stride arg2=byte_size arg3=(width<<16)\|height |
| `GFX_IPC_ATTACH_SURFACE`        | 0x0211 | arg0=window_id arg1=buffer_id arg2=borrow_id; the CLIENT owns the surface and lends it READ; a buffer smaller than the window's current stride x height is refused `GFX.INVALID` | arg1=buffer_id arg2=stride |
| `GFX_IPC_DETACH_SURFACE`        | 0x0212 | arg0=window_id arg1=buffer_id; withdraw before releasing, refused BUSY while presented | — |
| `GFX_IPC_SET_WINDOW_PARENT`     | 0x0213 | arg0=window_id (the caller's) arg1=parent window_id (the caller's, or one whose owner allowed it; 0 clears); see "Transient Windows" | — |
| `GFX_IPC_ALLOW_TRANSIENT`       | 0x0217 | arg0=window_id (the caller's) arg1=endpoint whose process may make its windows transient for it (0 withdraws) | — |
| `GFX_IPC_SPACE_INFO`            | 0x0218 | — (anyone); see "Spaces" | arg1=active space position arg2=space count |
| `GFX_IPC_SPACE_CREATE`          | 0x0219 | — (system.control); appends an empty plain space | arg1=new space position arg2=space count |
| `GFX_IPC_SPACE_REMOVE`          | 0x021A | arg0=position of a plain space (system.control) | arg1=active space position arg2=space count |
| `GFX_IPC_SPACE_SWITCH`          | 0x021B | arg0=position (system.control) | arg1=active space position arg2=space count |
| `GFX_IPC_RESP`                  | 0x0280 | every reply; arg0=WASMOS_ERR_NONE or a negative WASMOS_ERR_GFX_*                                | —                                                     |
| `GFX_IPC_ERROR`                 | 0x02FF | reserved; the compositor reports failures in `GFX_IPC_RESP`                                    | —                                                     |

#### Status Codes

```c
WASMOS_ERR_NONE            // success
WASMOS_ERR_GFX_INVALID     // bad argument or malformed request
WASMOS_ERR_GFX_PERMISSION  // window/buffer not owned by caller
WASMOS_ERR_GFX_UNSUPPORTED // operation not available
WASMOS_ERR_GFX_BUSY        // resource in use; retryable
WASMOS_ERR_GFX_IO          // device or buffer-mapping failure
// Set by the client library, not by the compositor:
WASMOS_ERR_GFX_NO_REPLY    // the request was not delivered or not answered
// Answered by the FBTEXT server (0x600-0x6FF):
WASMOS_ERR_GFX_UNSUPPORTED_REQUEST // unknown FBTEXT request
WASMOS_ERR_GFX_NO_RUNTIME_MODES    // no backend and no presenter to set modes
WASMOS_ERR_GFX_BAD_MODE_INDEX      // QUERY_MODES index out of range
WASMOS_ERR_GFX_MODE_TOO_LARGE      // mode does not fit the framebuffer mapping
WASMOS_ERR_GFX_MODE_SET_FAILED     // unknown mode, or the adapter refused it
WASMOS_ERR_GFX_MODE_SET_BUSY       // a mode change is already in progress
// Values are generated from the gfx domain in abi/errors.yaml.
```

#### Event Delivery

Events go to the window's owner endpoint, the one its `CREATE_WINDOW` came
from, and the client PULLS them. The compositor keeps a bounded queue per
owner endpoint (`event_queue.zig`); posting an event appends it to that
endpoint's queue and, when the endpoint has no notification outstanding, sends
it one `GFX_IPC_EVENTS_PENDING`. Nothing more is sent to it until it has
fetched its queue empty: a burst of events costs the client one message, and
the compositor never waits on a client's mailbox. A notification refused by a
full mailbox is sent again on a later pass of the compositor's loop, and an
endpoint told a second ago that has not fetched its queue empty is told again:
a notification or fetch the client lost, or a fetch the compositor refused,
delays its events rather than ending them.

The client answers a notification with `GFX_IPC_FETCH_EVENTS`, naming a
transfer buffer it owns and has lent the compositor with WRITE
(docs/architecture/12-dma-transfers.md); a buffer not lent by the caller's
process with WRITE is refused `GFX.PERMISSION`, a size below one record
`GFX.INVALID`. The compositor writes as many of the caller's queued events as
fit, oldest first, as `gfx_event_record_t` (`gfx_ipc.h`, 20 bytes):

```c
typedef struct {
    int32_t window_id;  /* the window the event is for */
    int32_t event_type; /* GFX_EVENT_* */
    int32_t arg1;       /* first payload word ("Event Types") */
    int32_t arg2;       /* second payload word */
    int32_t arg3;       /* third payload word, 0 where the type has none */
} gfx_event_record_t;
```

The reply says how many it wrote and how many are still queued. While any
are, the client fetches again without waiting for a notification; the fetch
that empties the queue re-arms the notification. A client keeps one buffer
per endpoint, lent once, for every fetch; releasing it revokes the grant.

One client cannot hold up or displace another's events: each endpoint's
queue is its own. A full queue drops that endpoint's oldest event. A pointer
event for the window the newest queued pointer event is for, with the same
buttons held, replaces it rather than queueing behind it: motion coalesces,
and every press and release stays its own event. A destroyed window's queued
events go with it.

One endpoint may own several windows: every record names its window in
`window_id` -- `GFX_EVENT_KEY` too, whose `arg1`..`arg3` are the key -- so a
client with several windows on one endpoint and one loop routes by it
(`examples/c/gfx_smoke`). A click on a window's close button drops only that
window's queued events, not the endpoint's.

#### Event Types (`gfx_event_record_t` payloads)

```c
GFX_EVENT_NONE          = 0
GFX_EVENT_FOCUS_GAINED  = 1
GFX_EVENT_FOCUS_LOST    = 2
GFX_EVENT_KEY           = 3   // arg1=Unicode code point the keymap types (0 if none)
                              // arg2: bit0=down, bit1=extended, bit2=shift, bit3=ctrl, bit4=altgr
                              // arg3=set-1 scancode (without the 0xE0 prefix bit1 stands for)
                              // Ctrl/Shift/AltGr arrive as keys of their own too (character 0)
GFX_EVENT_POINTER       = 4   // arg1=window_id, arg2=packed local x/y/buttons
GFX_EVENT_CLOSE_REQUEST = 5   // arg1=window_id
GFX_EVENT_RESIZE        = 6   // arg1=window_id, arg2=width/height packed u16 low16=w high16=h
GFX_EVENT_POINTER_GESTURE = 7 // arg1=window_id, arg2=packed local x/y/button/gesture
GFX_EVENT_WHEEL         = 8   // arg1=window_id, arg2=packed local x/y/signed notches
GFX_EVENT_SPACES        = 9   // arg1=active space position, arg2=space count;
                              // only for ALL_SPACES windows (see "Spaces")
```

Window geometry note:
- `CREATE_WINDOW` and `RESIZE_WINDOW` widths/heights are content dimensions.
- Compositor chrome is outside the client rect, so title-bar or border-size changes do not require app-side size adjustments.
- A drag of the resize handle is applied by the compositor itself (`handle_mouse_resize`, `gfx_compositor.zig`), not through `GFX_IPC_RESIZE_WINDOW`: every pointer motion of the drag sets the new size and pushes a `GFX_EVENT_RESIZE`, uncoalesced, so a client receives a run of resizes during one drag (libui applies one that arrives mid-chain when its surface chain ends, "libui Toolkit").

Pointer input note:
- `GFX_EVENT_POINTER` remains the continuous hover/state stream (`x`, `y`, full button mask) used for cursor tracking and compatibility with existing widgets.
- `GFX_EVENT_POINTER_GESTURE` is the higher-level contract for shared interactions that should not be rebuilt in every app: button `DOWN`, `UP`, `CLICK`, `DOUBLE_CLICK`, and drag `START`/`MOVE`/`END`.
- Gesture payloads encode a semantic button id (`LEFT`, `RIGHT`, `MIDDLE`) and a gesture kind, while still using content-local coordinates.
- A left press on the chrome -- close, maximize, title bar, or the resize handle, which overlaps the content's lower-right corner -- belongs to the chrome: until it is released, both streams report the left button up, so the window sees neither the press nor the release; other buttons keep their transitions.
- `GFX_EVENT_WHEEL` carries wheel travel to the window whose content is under the pointer: signed notches, positive rotated away from the user (scroll up), with the pointer's content-local position. The mouse drivers report the wheel in `MOUSE_IPC_MOVE_NOTIFY` arg3 (the PS/2 driver in IntelliMouse mode, virtio-input from `REL_WHEEL`). In libui a canvas hears it through its wheel callback (`ui_component_set_canvas_wheel`).

#### Transient Windows

A window can be made **transient for** another (`GFX_IPC_SET_WINDOW_PARENT`):
the shape of a dialog that belongs to a window, possibly of another process
(the file chooser over the app that asked for it).

- **Placement.** It is centred over the parent when the link is made.
- **Stacking.** Raising the parent raises its transient windows after it, so
  they stay above it.
- **Focus.** While visible, it takes any focus the parent would take; when it
  hides or goes while focused, the focus returns to the parent.
- **Lifetime.** The link is the parent's window id, which is never reused, so
  a link to a window that has gone simply finds nothing. Self-parenting and
  cycles are refused `GFX.INVALID`. The caller must own the transient window;
  the parent is only looked up, never changed. A transient window whose
  process ends gives the focus back like one that hides.
- **Consent.** A transient window takes its parent's focus, and so the keys
  typed into it: a window of another process can be a parent only if its
  owner allowed the caller's process (`GFX_IPC_ALLOW_TRANSIENT`, one process
  per window, a later allowance replacing the earlier); otherwise
  `GFX.PERMISSION`. An app grants the dialog service before each request (the
  compositor hears the grant before the service, having heard the request,
  asks for the link).
- **One level.** Focus redirection follows a parent's visible transient
  window, not that window's own transients: a dialog over a dialog is not
  modelled.

#### System-Modal Windows

A window with `GFX_WINDOW_FLAG_SYSTEM_MODAL` is the only thing on screen that
takes input while it is visible: the shape of a question the system asks the
user and nothing else may answer, such as the workbench's confirmation before
it starts a privileged package for another process (#557).

- **Who.** The owner must hold `system.control` (`GFX.PERMISSION` otherwise),
  asked of the request's source endpoint through the native API's
  `ipc_endpoint_has_cap`. One window carries the flag at a time; asking for a
  second is `GFX.BUSY`.
- **Input.** It takes the focus itself when it comes up -- not a transient
  window of its, which is neither painted nor hit while it is up -- and keeps
  it: `GFX_IPC_FOCUS_WINDOW` on any other window answers `GFX.BUSY`, a new
  window's first frame does not take the focus, and a press outside it changes
  nothing. Pointer hit-testing finds only it, so every pointer, gesture and
  wheel event goes to it; a press, drag or resize in progress when it came up
  is dropped. Keys follow the focus. Its owner cannot move it off the screen.
- **The screen beneath.** The scene without it, as it is when the window is
  first composed, box-blurred (radius 6, three passes) and darkened, is kept in
  a private buffer and shown around the window. It is not updated while the
  window is up -- nothing beneath it is shown changing -- except that after a
  display mode change it is made anew from the scene at that time. Without
  memory for it the screen beneath is a flat shade (asked for again only after
  a geometry change or the next modal window).
- **Lifted** when the window is hidden, its flag cleared, it is destroyed, or
  its process ends -- the owner is looked for on every pass of the event loop,
  not only at the idle housekeeping; the modal state is dropped before the
  focus moves, and the focus returns to the window that had it before, if that
  is still there and may take it. The compositor logs `[gfx] system modal
  window <id>` and `[gfx] system modal lifted`, which tests observe
  (`tests/test_system_modal.py`, with `examples/zig/system_modal`).

#### Desktop Layer

A window with `GFX_WINDOW_FLAG_BOTTOM` lies in the bottom layer, the mirror of
`TOPMOST`: below every ordinary window, the shape of a desktop (the
workbench's, "Workbench"). The compositor holds no desktop policy beyond the
layer.

- **Stacking.** It has z 0, below every ordinary window (numbered upward from
  1); nothing raises it -- not a click, not `GFX_IPC_FOCUS_WINDOW` -- while a
  window transient for it is raised as usual. Windows of one layer (`TOPMOST`
  or `BOTTOM`) stack among themselves by window id, the newest above; painting
  and hit-testing order alike. Clearing the flag stacks the window like one
  just raised.
- **Focus.** A click focuses it as any window (unless `NO_ACTIVATE`), and
  `FOCUS_WINDOW` may; its first frame does not take the focus, so a desktop
  coming up never takes it from the windows above. The compositor has no
  window cycling of its own; a task list (the workbench's Windows menu) reads
  `GFX_IPC_LIST_WINDOWS`, which a desktop leaves with `NO_TASK_LIST`.
- **Hit-testing** is unchanged: the pointer reaches it where no other window
  is. Under a system-modal window it is part of the frozen scene like any
  other window.
- **Refused** together with `TOPMOST` or `SYSTEM_MODAL`: `GFX.INVALID`. It
  needs no capability: a window below every other covers nothing. Tests:
  `tests/test_desktop.py` with `examples/c/desktop_layer`.

#### Spaces

The screen shows one **space** at a time, modelled on macOS: an ordered list
of spaces, each holding its windows, with the windows that are on every space
(the shell's bar and desktop) shown over all of them. Fullscreen is not a
window state but a space of its own. The compositor holds the mechanism; the
workbench decides when spaces are made and removed.

- **The model.** Spaces are positions `0..count-1`; one is active. A space has
  no record of its own: a window names its space's position, and a space is a
  fullscreen space while a fullscreen window is on it. So there is always at
  least one plain space, and inserting or removing a space renumbers the
  windows (`spaces.zig`, pure, covered by `tests/unit/test_gfx_spaces.zig`). A
  position names a space only until the list changes, which
  `GFX_EVENT_SPACES` announces.
- **What is shown.** A window is painted and hit when it is not `INVISIBLE`
  and is on the active space, or is `ALL_SPACES` (unless the active space is a
  fullscreen space without the bar), or is the system-modal window, which is
  in charge of every space. Focus hand-offs (a transient window's parent, the
  focus coming back after a modal window) consider only shown windows, and a
  window's first frame takes the focus only when it is shown.
- **New windows** open on the active space.
- **Switching** (`GFX_IPC_SPACE_SWITCH`, Ctrl+Left/Right) ends any press, drag
  or resize in progress, focuses the topmost window of the new space itself
  that may take the focus (keeping a focused `ALL_SPACES` window, else
  blurring, when it has none), repaints, logs `[gfx] space <n> of <count>`
  (1-based; tests observe it) and sends `GFX_EVENT_SPACES`.
  `GFX_IPC_FOCUS_WINDOW` on a window of another space switches to that space
  first, so a task list's entry goes to its window -- when the caller owns the
  window or holds `system.control`; anyone else is refused `GFX.PERMISSION`,
  as `SPACE_SWITCH` refuses them. An `ALL_SPACES` window is focused without a
  switch. A window whose `ALL_SPACES` is cleared stays on the active space.
- **Plain spaces.** `GFX_IPC_SPACE_CREATE` appends an empty space (the active
  one stays). `GFX_IPC_SPACE_REMOVE` removes a plain space: its windows move
  to the nearest plain space before it (after it, when there is none before),
  which is shown if the removed one was; a fullscreen space never receives
  them. The only plain space and a fullscreen space are refused
  `GFX.INVALID`.
- **Keys.** The key-forward path takes Ctrl+Left and Ctrl+Right (extended,
  Ctrl held) and switches to the space before or after the active one; the
  list does not wrap. Both the press and the release are taken, so the focused
  window sees neither -- unless it holds `GRAB_SPACE_KEYS` (a game that fires
  with Ctrl, Doom) or a system-modal window is up; then they are keys like any
  other. On a macOS host these keys belong to macOS's own Spaces; the
  host-side Kconfig option `WASMOS_QEMU_FULL_GRAB` opens the interactive QEMU
  window with `full-grab=on` so they reach the guest (docs/BUILD_SYSTEM.md).
- **The strip.** A `RESERVE_TOP` window (the bar) keeps the screen from the
  top to its bottom edge -- the lowest such edge among the windows that are
  not hidden, whichever space is active. A maximized window fills the **work
  area** below it and keeps its chrome: maximize is not fullscreen. When the
  strip moves -- a `RESERVE_TOP` window's flags, size or place change, or it
  goes -- maximized and fullscreen-with-bar windows are refitted.
- **Fullscreen.** Setting `FULLSCREEN` or `FULLSCREEN_WITH_BAR` records the
  window's position and size, inserts a space right after the window's, moves
  the window there without chrome, fits it -- the display for `FULLSCREEN`,
  the work area for `FULLSCREEN_WITH_BAR` -- and shows that space. On a
  `FULLSCREEN` space the window is alone: the bar and the desktop are not
  shown; on a `FULLSCREEN_WITH_BAR` space they are. Switching between the two
  variants keeps the space and refits. Clearing the flag gives the window its
  position and size back and ends the space: its windows (including any
  opened there meanwhile, such as a dialog) move to the nearest plain space
  before it -- the one the window came from, past any fullscreen spaces
  entered from it since -- else after it, which is shown if the fullscreen
  space was. A fullscreen window that is destroyed or whose process ends
  takes its space along the same way. A display mode change refits fullscreen
  and maximized windows (with a `GFX_EVENT_RESIZE`); other windows are kept
  on screen.
- **Refused.** A fullscreen flag together with the other one, `TOPMOST`,
  `BOTTOM`, `SYSTEM_MODAL` or `ALL_SPACES` is `GFX.INVALID`. `ALL_SPACES`,
  `RESERVE_TOP` and the create, remove and switch requests need
  `system.control` (`GFX.PERMISSION`): they arrange the whole screen, which is
  the shell's to do. `SPACE_SWITCH` answers `GFX.BUSY` while a system-modal
  window is up. `GFX_IPC_SPACE_INFO` is anyone's.
- **The shell hears of it.** `GFX_EVENT_SPACES` (active position, count) goes
  to the owner of each `ALL_SPACES` window, naming that window, after every
  change of the active space or the list; there is no subscription, since the
  windows that are on every space are the shell's. In libui a window hears it
  through `ui_window_on_spaces`.
- **Not modelled yet:** an overview of all spaces, moving a window to another
  space, swipe gestures (#581).

Tests: `tests/test_spaces.py` with `examples/c/spaces` (`spaces` and
`spaces_unprivileged`), and the fullscreen cases of `tests/test_doom.py`.

#### Pointer in sysfs

The compositor publishes the pointer at `/sys/gfx/pointer`
([sysfs](40-sysfs.md)): a LEAF whose value is the pointer's screen position
as the compositor holds it, `x y` in pixels from the top-left corner,
newline-terminated. The compositor renders it from `g_pointer_x` and
`g_pointer_y` when a reader opens the file, so a read reports every mouse
notify the compositor has handled by then and nothing it has not. It
registers `gfx` and `gfx/pointer` through the native sysfs owner helper on an
endpoint of its own, again whenever a sysfs appears.

The node is how a test confirms where a relative move left the pointer before
it presses or releases (`GuestPointer`, `scripts/qemu_test_framework.py`, doc
27 "Placing the pointer"). A relative move
is not a position: QEMU's PS/2 mouse turns motion into packets only when an
input event syncs it and only while its queue has room, holding the rest
until the next input event; virtio-input drops a report the guest has no
buffer for. While a node is open, a synchronous compositor call (font or fb,
#1034) delays its render.

---

### File Chooser (`src/services/filechooser/`)

The system's open dialog: one process shows it for any app that asks, so no
app builds its own and the dialog is the same in every language. A
supervised unit started by `sysinit.rc`, a libui app (explorer's look) whose
window is opened INVISIBLE (`ui_open_with_flags`) and lives as long as the
process.

**Protocol** (`abi/opcodes.yaml`, subsystem `filechooser`, 0x1600; errors
domain `filechooser`). The service registers the name `filechooser` for its
window's own endpoint, so requests arrive on the window's loop beside the
compositor's events.

| Opcode | Arguments | Answer |
|--------|-----------|--------|
| `FILECHOOSER_IPC_OPEN_REQ` | a request in a client-owned buffer lent READ\|WRITE: `arg0` buffer, `arg1` offset, `arg2` size | deferred, once the user acts: `RESP` with `arg1` paths and `arg2` path-list bytes at `result_off`; or `ERROR` `CANCELLED`, `BAD_REQUEST`, `NO_ROOM`, `NO_WINDOW`, `BUSY` (or `NOMEM`) |

```c
typedef struct __attribute__((packed)) {
    uint16_t version;       /* WASMOS_FILECHOOSER_VERSION (1) */
    uint16_t bytes;         /* sizeof(wasmos_filechooser_request_t) */
    uint32_t flags;         /* WASMOS_FILECHOOSER_FLAG_DIRECTORY: choose a folder */
    uint32_t parent_window; /* the requester's window, 0 for none */
    uint32_t title_off, title_len;   /* strings in the same region, */
    uint32_t filter_off, filter_len; /* offsets from its start: */
    uint32_t start_off, start_len;   /* ';'-separated suffixes, start dir */
    uint32_t result_off, result_cap; /* where the path list goes */
} wasmos_filechooser_request_t;
```

- **The client owns the request** and the answer's room: the chooser copies
  the descriptor and strings out when the request arrives (after
  `xfer_buffer_lent_by` proves the requester lent it) and writes the answer
  into the same region before replying. The client releases the buffer after
  the answer, which revokes the grant.
- **A path list** is absolute paths, each NUL-terminated, back to back -- the
  payload a future drag-and-drop event is to carry, so an app handles paths
  the same way whether they come from its arguments, the dialog or a drop.
- **One dialog at a time.** Requests are served in arrival order; the dialog
  shows for the first, made transient for the request's `parent_window` (which the requester allowed, see
  "Transient Windows"), and focused. A requester has at most four requests
  waiting; more are refused `BUSY`. A requester that ends (the chooser hears its hangup) withdraws
  its requests, and the dialog hides if it showed for it.
- **The dialog.** Up and the current directory; the entries (folders first,
  then the files the filters allow); a name field; Cancel and Open. A double
  click opens a folder or chooses a file; Enter or Open takes the field -- a
  directory opens (`CHDIR`), anything else is chosen if `STAT` finds it; in directory mode an empty field chooses the folder shown. The
  close button cancels; the window hides and the process stays. A symbolic
  link carries the link arrow and is a folder or a file as the STAT that
  follows it finds (doc 18, "Symbolic Links", "Graphical views").
- **Browsing** is fs-manager's per-connection working directory: `CHDIR`
  (answering the canonical path) and chunked `READDIR` into a buffer the
  chooser owns. Nothing blocks: one fs request is in flight at a time and
  its answer arrives on the window's loop (an `FS_IPC_RESP` handler that
  accepts only fs-manager's answer to it); the registry's registration is an
  intent.
- **What it does is logged** (`[filechooser] open`, `showing <dir> (<n>
  entries)`, `chose <path>`, `cancelled`, `withdrawn`), which tests observe.

Clients: `src/libc/zig/filechooser.zig` and `wasmos/filechooser_client.h`
(prepare the request, its message arguments, read the answer, release). The
media player's Add uses it.

---

### Workbench (`src/services/workbench/`)

The desktop shell: a supervised libui app (`sysinit.rc`, `restart=always`)
whose topmost, chrome-less bar spans the display: `WasmOS` (Reboot,
Shutdown), **Applications**, **Windows**, **Space** *n*/*count*, and a
clock; and below every window, its desktop. Both are on every space
(`ALL_SPACES`, "Spaces"), and the bar keeps its strip (`RESERVE_TOP`), so
maximized windows fill the area below it. The compositor holds no desktop
policy; the workbench is an app like any other.

- **The desktop** (`desktop.c`) is a window in the bottom layer ("Desktop
  Layer"), opened with `ui_app_open_desktop`: the display's size when it
  opens, chrome-less, left out of the task list. It shows a grid of icons --
  cells of 96 x 88 px filled top to bottom, then left to right, below the bar
  -- of **Computer** (the explorer at `/`), **User files** (the explorer at
  `/user`, shown while the desktop directory, which lives on the user volume,
  is there), then the entries of the desktop directory `/user/desktop`:
  folders, then files, each by name (letters folded), names starting with `.`
  left out. A symbolic link is a folder or a file as the STAT that follows it
  finds and carries the link arrow (`UI_BADGE_LINK`) at its icon's
  bottom-left corner (doc 18, "Symbolic Links", "Graphical views"). Computer, User files and folders are drawn with the workbench's
  own full-color SVG icons (`src/services/workbench/desktop_icons/`, converted
  to TinyVG at build time, embedded with `#embed` and registered with the window when it opens; an icon that
  does not register keeps its Lucide glyph). A folder opens in the explorer;
  a package (`*.wap`) is named and drawn as its app manifest says and is
  started as a menu click is (the user's own action, through `launch_path`);
  another file opens in the first app of the catalog that opens its type
  (below, "Documents"), or logs `[workbench] desktop: nothing opens <path>`.
  The app registry describes each package (`APPREG_IPC_DESCRIBE_REQ`, doc 23,
  "App Registry"), one at a time, when it appears and again whenever the
  registry's listing changes: one no trusted key verified carries the amber
  open padlock, one whose signature does not match its bytes the red
  crossed-out padlock, at the icon's corner; one the naming rule renames
  shows under its file name, and one whose icon the registry withholds shows
  the package icon. An error answer fails closed: unverified, under the file
  name, with the package icon; so does one whose path is too long to ask
  about. A package keeps what it was last told until the next answer while
  the scan reads the same manifest (name, icon and capabilities); a file at
  the same path whose manifest reads differently is described afresh, and
  one overwritten in place with the same manifest shows the earlier answer
  until the registry's listing changes. Until its first answer a package
  shows as its manifest says, without a badge. Logged as
  `[workbench] desktop trust <path>: <trust>[ renamed][ unchecked][ withheld]`
  when a marked package's look changes. `.wap` matches in any case (a FAT
  volume without long names lists files in capitals).
  A click selects, a double click or
  Enter opens, the arrow keys move the selection, drawn as a rounded box; an
  empty part of the desktop clears it. Logged as
  `[workbench] desktop: <n> items` when what it shows changes and
  `[workbench] desktop open <name>`.
- **Listing the desktop directory** is part of the scan below: while the
  desktop is open, every scan of the search path lists it after the search
  path, and a scan of the desktop directory alone runs when its listing is 5 s
  old or the desktop was clicked since. A scan that cannot start (its transfer
  buffer refused) is tried again after 1000 ticks. A directory that is not there is an empty listing. The
  desktop window's size does not follow a later display mode change (the bar's
  does not either, #594). No context menu, renaming, deleting or dragging yet
  (#591, #592).

- **Windows** lists the running applications' windows, grouped by owning
  process; an entry focuses its window, on whichever space it is (the
  compositor shows that space). Refreshed every ~10 s while closed. A group
  is named by the display name the process's package gives, with its icon,
  asked once per process (`PROC_IPC_APP_ASSET`, doc 09, "Package Assets") and
  logged as `[workbench] app <pid>: <name>[ (icon)]`; until then, and for a
  process without a manifest, by the process's name.
- **Space** *n*/*count* names the active space, from `GFX_IPC_SPACE_INFO` at
  start and every `GFX_EVENT_SPACES` the bar hears after
  (`ui_window_on_spaces`); logged as `[workbench] space <n> of <count>`. **New
  space** appends a space and switches to it; **Remove this space** removes
  the active one (its windows go to the nearest plain space before it). Ctrl+Left/Right
  switch without the menu.
- **Applications** lists the installed applications, one submenu per
  category, one entry per launcher of every package whose app manifest has
  launchers (doc 13, "App Manifest"), each with its icon (the launcher's
  `icon`, else the app's, as a vector icon; else `UI_ICON_APP_WINDOW`).
  Selecting an entry starts the package with the launcher's `args`, and
  closes the whole menu. A process may start a package only with capabilities
  it holds itself, so the workbench holds the shell's (`svc.control`,
  `keyring.admin`, `apps.install`, `fs.inspect`, `system.control`) to start the terminal
  (doc 10).
- **Launching for someone else** (#557). Holding the shell's capabilities,
  the workbench would lend them to any process that asked it to start a
  package. So a launch asked for by another process (`WORKBENCH_IPC_LAUNCH_REQ`)
  starts at once only when the package declares nothing beyond `ipc.basic` and
  `dma.buffer`, or the requester (the request's source endpoint,
  `ipc_endpoint_has_cap`) holds `spawn.grant` or every kind the package
  declares -- it could have started it itself. Otherwise the workbench asks
  the user in a second window of its own, opened `GFX_WINDOW_FLAG_SYSTEM_MODAL`
  ("System-Modal Windows"): `<requester> wants to start <package>. It gets:
  <capabilities>`, Start (Enter) and Cancel (Esc); closing it is a Cancel. One
  question is shown at a time, the others wait. A click in the menu is the
  user's own action and is not asked about. What a package declares is read
  with the scan for menu entries and by a one-package probe (`pkg_probe.c`) for
  a launch by path (`wasmos_wap_cap_mask`). Every start is a watched spawn
  (`PROC_IPC_SPAWN_WATCHED`) bounded by those capabilities
  (`SPAWN_WATCH_FLAG_CAP_LIMIT`), so a package put in its place afterwards
  cannot start with more; the child's lifecycle events come to the service
  endpoint and are dropped. Logged as `[workbench] asking: ...`, `confirmed
  <name>`, `cancelled <name>`.
- **Verified at start** (#974). The registry's trust is advisory: until a
  refresh it lists the build's packages from the build's catalog, unread
  (doc 23, "App Registry"). A start of a package the registry lists as
  verified (system or publisher), from the menu or for another process,
  carries `SPAWN_WATCH_FLAG_VERIFIED`, and the process manager refuses it
  with `proc_spawn.NOT_VERIFIED` when the package no longer verifies so
  (doc 09, "Watched Spawn"). The workbench then asks the registry about the
  package afresh (`APPREG_IPC_DESCRIBE_REQ`; while the desktop's describe
  holds the one slot it waits) and puts the question in the same window,
  whoever asked: `<package> changed since it was listed.`, with the trust
  it has now. Start sends it again, carrying the flag only if that trust is
  verified; a second refusal ends the launch. Logged as `[workbench] <path>
  is not as listed: now <trust>` and `[workbench] asking again: ...`. The bar and the question are two windows on one
  endpoint and loop (`ui_app_t`, "Event model").
- **The search path** is `APP_PATH` from the kenv store (doc 24), exported by
  `sysinit.rc` as `/wasmos/apps:/examples/apps:/wasmos/system/utils`; the same is the default
  when it is unset (`DEFAULT_APP_PATH`). A configuration without the examples
  volume has no `/examples/apps` segment in either (doc 42, Decision 11). Only absolute directories are searched.
- **The scan** (`app_scan.c`) runs on the window's loop without blocking:
  per directory `CHDIR` and chunked `READDIR`, per `*.wap` `OPEN`, `READ` of
  the header and then up to the end of the asset table (no `SEEK`; a header
  placing the table beyond `WASMOS_APP_MAX_ASSET_BYTES` is skipped), `CLOSE`;
  then `CHDIR` back to the root. One request is in flight at a time, a
  callback-form request of the libsys fs layer on the window loop's fs
  channel ([Completion Channels](33-completion-ports.md)). A scan
  starts only while no start the workbench sent is waiting for the process
  manager's answer (or one has waited past the stall limit), since the
  process manager gives a new process its starter's working directory. A
  directory that is not there and a package that cannot be read or parsed are
  skipped, whatever the refusal (nothing is sent again, `FS_BUSY` included);
  a request the fs layer cannot send fails the scan. A failing scan still moves the working directory back to the root,
  unless the filesystem stopped answering (a request unanswered for 3000
  ticks is cancelled and abandons the scan). The manifest is read
  with libsys `wasmos/wap_meta.h` (`app_catalog.c`).
- **When it scans:** at start, whenever the menu is opened, after every LIST,
  and on a timer until a scan has succeeded. A new catalog replaces the menu
  once it is closed, since rebuilding under an open popup would close it.
- **Launching during a scan:** a process starts in its starter's working
  directory, which the scan moves, so a launch asked for while a scan runs is
  sent once the scan has ended (and left the root behind). The registry's
  listing (below) ends the search path's part of a scan in flight
  (`app_scan_drop_apps`): after the request in flight -- a package it opened
  is closed -- the scan lists the desktop directory when asked for it and
  moves back to the root, so a launch waits for a few requests, not for every
  package of the search path (#1192). Logged as
  `[workbench] applications: <n> (status <code>)` and `[workbench] launch
  <name>: <pid or code>`.

**Protocol** (`abi/opcodes.yaml`, subsystem `workbench`, 0x1700; errors
domain `workbench`). The workbench registers the name `workbench` for an
endpoint of its own, which serves the same catalog the menu shows (the newest
scan's). A request is a `wasmos_workbench_request_t`
(`wasmos_driver_abi.h`) in a client-owned buffer lent READ|WRITE: `arg0`
buffer, `arg1` offset, `arg2` size; `xfer_buffer_lent_by` proves the lender.

| Opcode | Request | Answer |
|--------|---------|--------|
| `WORKBENCH_IPC_LIST_REQ` | `cursor`, `result_off`, `result_cap` | `RESP` `arg1` entries, `arg2` bytes of `<category>\t<name>\t<path>\n` lines at `result_off` (whole lines; a tab or newline inside a field becomes a space; names of 128 bytes or more are left out), `arg3` next cursor (0: complete); `BAD_REQUEST` when not even the next line fits |
| `WORKBENCH_IPC_LAUNCH_REQ` | `name_off`, `name_len`: an entry's name; or with `flags` `WASMOS_WORKBENCH_LAUNCH_PATH`, a package's absolute path and an argument list at `args_off`/`args_len` | deferred until the package started -- after the user's answer when one is asked (above): `RESP` `arg1` pid, or `ERROR` `CANCELLED` (declined), `BAD_PACKAGE`, or the process manager's code |

Both answer `ERROR` `BAD_REQUEST`, and `NOT_READY` (retryable) until a
scan has succeeded; LAUNCH also `UNKNOWN_APP`, and `BUSY` when a question for
the same requester is waiting or one of its launches was declined in the last 5 s.

**Documents.** The catalog also holds every extension the search path's app
manifests claim (`documents`, doc 13), whether or not the package has
launchers. The apps that open a file are those claiming its last suffix after
a dot (ASCII case ignored; a name whose only dot is its first byte has none),
one per package (its editor claim when it has both), editors before viewers,
then by display name and path (`app_catalog_openers`). The first is the one a
double click opens: the app is started by path, the document's absolute path
its one argument, as LAUNCH by path starts it (the same question rules). The cursor is an index into the
newest catalog, so a rescan landing between two LIST requests may repeat or
skip an entry. The `apps` utility
(`src/utils/apps`) is a client: `apps` lists, `apps run NAME` starts; it
declares the shell's capabilities, which it holds when the shell starts it, so
`apps run` from the shell is not asked about. The explorer is the other: it
hands every package it opens to the workbench by path, holding no authority to
give one itself, and asks the app registry's OPENERS (doc 23) for any other
file it opens, starting the first app on it the same way (a file no app opens
shows its kind and size).

**The app registry.** When the service `appreg` runs (doc 23), the workbench
follows it by name and asks it to WATCH; the Applications catalog is then the
registry's LIST, read again on every `APPREG_IPC_CHANGED`, and the workbench's
own scan of the search path is the fallback for a system without the
registry, or for the time before its first listing and after it ends; a
listing that arrives during that scan stops it reading packages. Logged as `[workbench] applications: <n> (registry generation
<g>)`. An entry the registry could not verify carries a badge in the menu:
the amber open padlock (`UI_BADGE_UNVERIFIED`) for an unsigned package or one
started under a `trust allow`, the red crossed-out padlock
(`UI_BADGE_ALTERED`) for one whose signature does not match its bytes; each
badged entry is logged as `[workbench] badge <name>: unverified|altered`. The
start question for such a package says so on its "From:" line ("unverified
publisher", or "altered: the system will refuse it"). A document the desktop
opens goes to the registry's first opener the same way.

---

### FONT IPC (0xA00–0xAFF)

Font service interface. Defined in `src/libc/include/wasmos/font_ipc.h`.

#### Opcodes

| Opcode                           | Value | Request args                                                      | Reply args                                            |
|----------------------------------|-------|-------------------------------------------------------------------|-------------------------------------------------------|
| `FONT_IPC_OPEN_FONT_REQ`         | 0xA00 | arg0=font_id arg1=px_size (1–256)                                 | arg1=handle_id                                        |
| `FONT_IPC_GET_METRICS_REQ`       | 0xA01 | arg0=handle_id                                                    | arg1=ascent(i32) arg2=descent(i32) arg3=line_gap(i32) |
| `FONT_IPC_MEASURE_GLYPH_REQ`     | 0xA03 | arg0=buffer_id arg1=offset arg2=size arg3=borrow_id; `font_raster_request_t` + UTF-8 run in a client-owned buffer | arg1=pack(w,h) arg2=pack(x0,y0) arg3=advance_x        |
| `FONT_IPC_RASTER_GLYPH_INTO_REQ` | 0xA04 | as MEASURE; the descriptor also names the caller's mask buffer and its borrow | arg1=pack(w,h) arg2=pack(x0,y0) arg3=advance_x        |
| `FONT_IPC_RESP`                  | 0xA80 | success reply; arg0=WASMOS_ERR_NONE                                | —                                                     |
| `FONT_IPC_ERROR`                 | 0xAFF | error reply; arg0=WASMOS_ERR_FONT_*                                   | —                                                     |

`pack(w,h)` uses `sys.packU16Pair` (w in low 16, h in high 16);
`pack(x0,y0)` uses `sys.packS16Pair`.

#### Font IDs

```c
FONT_ID_ROBOTO      = 1   // /wasmos/system/fonts/roboto.ttf
FONT_ID_ROBOTO_MONO = 2   // /wasmos/system/fonts/roboto_mono.ttf
FONT_ID_NOTO_SERIF  = 3   // /wasmos/system/fonts/roboto_serif.ttf
FONT_ID_ICONS       = 4   // /wasmos/system/fonts/icons.ttf (Lucide, libui_icons.h)
```

The build generates every file (`scripts/fetch_fonts.py` from the pins in
`scripts/buildgen/font_sources.py`; see `docs/BUILD_SYSTEM.md`). The icon font
holds exactly the Lucide icons `src/libui/include/wasmos/libui_icons.h` lists,
at Lucide's own Private Use Area codepoints.

#### Status Codes

```c
WASMOS_ERR_NONE             // success
WASMOS_ERR_FONT_INVALID
WASMOS_ERR_FONT_PERMISSION
WASMOS_ERR_FONT_UNSUPPORTED
WASMOS_ERR_FONT_IO
WASMOS_ERR_FONT_BUSY
WASMOS_ERR_FONT_NO_MEMORY
// Values are generated from the font domain in abi/errors.yaml.
```

---

### Native Driver API (`wasmos_driver_api_t`)

Defined in `src/drivers/include/wasmos_native_driver.h`. Both graphics
services are native ELF drivers and receive the full API table. The parts they
use most, abridged:

```c
typedef struct {
    uint64_t framebuffer_base;
    uint64_t framebuffer_size;
    uint32_t framebuffer_width;
    uint32_t framebuffer_height;
    uint32_t framebuffer_stride;       // pixels per row
    uint32_t framebuffer_gop_pixel_format;  // UEFI GOP enum; 0=RGBX, 1=BGRX
} nd_framebuffer_info_t;

// xfer-buffer object model (native driver side)
ND_BUFFER_KIND_XFER        = 1u
ND_BUFFER_KIND_FRAMEBUFFER = 2u
ND_BUFFER_BORROW_READ      = 0x1u
ND_BUFFER_BORROW_WRITE     = 0x2u
// void *xfer_buffer_acquire(kind, size, &out_buffer_id)
// int   xfer_buffer_borrow(grantee_endpoint, buffer_id, flags) -> borrow_id
// int   xfer_buffer_unborrow(borrow_id)  /  int xfer_buffer_release(buffer_id)
// uint32_t xfer_buffer_borrowed_size(borrow_id)   -- what a mapped borrow holds
// int   ipc_endpoint_has_cap(endpoint, cap)    -- 1/0: does its owner hold cap
// int   xfer_buffer_lent_borrow(buffer_id, lender_endpoint, flags) -> borrow_id
//                         -- this service's borrow, if the endpoint's process lent it

// notification endpoints and notify grants (v20; doc 09, "Notify Grants")
// int   ipc_notify(sender_ctx, endpoint)           -- raise an owned or granted doorbell
// int   ipc_notification_create(&out_endpoint)
// int   ipc_notify_grant(owner_ctx, endpoint, grantee_endpoint)
// int   ipc_notify_revoke(owner_ctx, endpoint, grantee_context)
// int   ipc_notification_take(owner_ctx, endpoint) -> count, read and cleared

// ABI versioning
WASMOS_NATIVE_ABI_MAGIC   = 0x574E4150u  /* 'WNAP' */
WASMOS_NATIVE_ABI_VERSION = 20u
```

The compositor acquires the framebuffer as an owned xfer buffer via
`api().xfer_buffer_acquire(ND_BUFFER_KIND_FRAMEBUFFER, fb_size, &g_fb_buffer_id)`,
which returns a direct pointer to the linear scanout surface. That kind, and
`framebuffer_info`, need the `mmio.map` capability, which the compositor's
manifest declares (#762).
It also uses `api().sched_ticks()` to time shared pointer gestures such as
double-click detection.

---

### Compositor Internals (`gfx_compositor.zig`)

#### Rounded Corners

A chromed window that is not maximized has corners rounded to
`blit.CORNER_R` (8 px), with its one-pixel border following the arc. The
compositor paints bottom to top over the whole compose region and never skips
what a window covers, so a corner is the pixels a window leaves showing what
lies under it: `blit.saveCorners` keeps those pixels before the window is
painted and `blit.roundCorners` blends them back by their coverage of the
outline (4 x 4 samples per pixel), anti-aliasing the arc. Only pixels inside
the compose clip are saved and blended, as only the clip reaches the scanout. A window
smaller than two radii, a maximized window and a chrome-less one keep square
corners. Hit-testing is unchanged: the rectangle is the window's, corners
included (the resize handle lies in the lower-right one).

The close and maximize buttons are discs with thin symbols (`blit.drawGlyph`,
coverage masks computed at compile time), anti-aliased against the title bar.

#### Key Constants

```zig
GFX_MAX_WINDOWS    : usize = 32
GFX_MAX_BUFFERS    : usize = 64
GFX_MAX_DAMAGE_RECTS : u32 = 256
GFX_EVENTS_PER_CLIENT : usize = 64
GFX_EVENTS_RENOTIFY_TICKS : u32 = WASMOS_SCHED_TICK_HZ  // 1 s
GFX_MAX_GLYPH_CACHE: usize = 64
GFX_MAX_GLYPH_BYTES: usize = 4096
GFX_MAX_TITLE_LABEL: usize = 24  // title characters drawn in the chrome
GFX_WINDOW_TITLE_MAX: usize = 47
GFX_WINDOW_MIN_DIM : u32 = 1
GFX_WINDOW_MAX_DIM : u32 = 8192

// Window chrome geometry
CHROME_BORDER      : i32 = 1
CHROME_TITLE_H     : i32 = 24   // title bar height in pixels
CHROME_CLOSE_SZ    : i32 = 14   // close button size
CHROME_CLOSE_PAD   : i32 = 6    // close button inset from the right edge
CHROME_MAX_SZ      : i32 = 14   // maximize button size
CHROME_MAX_PAD     : i32 = 3
CHROME_BTN_GAP     : i32 = 4
CHROME_MAX_HIT_W   : i32 = 30
CHROME_RESIZE_HANDLE_SZ : i32 = 12
CHROME_TITLE_FONT_PX    : u32 = 14
CURSOR_W : i32 = 9
CURSOR_H : i32 = 14
```

#### Core Data Structures

```zig
const window_slot_t = struct {
    in_use: bool,
    owner_endpoint: u32,
    window_id: u32,          // monotonically assigned from g_next_window_id
    x: i32, y: i32,          // screen-space top-left
    width: u32, height: u32, // content area (excluding chrome)
    z: u32,                  // z-order (lower = behind)
    generation: u32,         // incremented on resize; invalidates buffer bindings
    current_buffer_id: u32,  // buffer presented via PRESENT_WINDOW
    is_maximized: bool,
    restore_x: i32, restore_y: i32, restore_w: u32, restore_h: u32, // pre-maximize
    flags: u32,              // GFX_WINDOW_FLAG_* bitmask (set via SET_WINDOW_FLAGS)
    title: [48]u8, title_len: u8,
    parent_window_id: u32,   // the window this one is transient for, 0 for none
    transient_grantee: u32,  // endpoint allowed to be transient for this one
    space: u32,              // position of the window's space
    fs_restore_x: i32, fs_restore_y: i32, fs_restore_w: u32, fs_restore_h: u32, // pre-fullscreen
};

const buffer_slot_t = struct {
    in_use: bool,
    owner_endpoint: u32,
    buffer_id: u32,          // the client's transfer-buffer ID
    width: u32, height: u32,
    stride_bytes: u32,       // width * 4 (BGRA32)
    state: buffer_state_t,   // .allocated or .acquired
    bound_window_id: u32,
    bound_window_generation: u32,
    mapped_pixels: ?[*]const u32, // mapped once at ATTACH, until the slot is freed
    borrow_id: u32,          // the client's borrow of the surface it lent
};

// event_queue.zig: one Queue(GFX_EVENTS_PER_CLIENT) per owner endpoint,
// with whether that endpoint has a GFX_IPC_EVENTS_PENDING outstanding.

const glyph_cache_entry_t = struct {
    valid: bool,
    codepoint: u32,
    w: i32, h: i32,
    x0: i16, y0: i16,
    mask_len: usize,
    mask_data: [4096]u8,   // alpha mask, copied out of the lent mask buffer
};
```

`handle_set_window_flags` (`GFX_IPC_SET_WINDOW_FLAGS`) writes `window.flags`.
The defined bits are `GFX_WINDOW_FLAG_TOPMOST`, `NO_CHROME`, `INVISIBLE`,
`PASSTHROUGH_ZERO`, `NO_ACTIVATE`, `NO_CONTENT`, `NO_TASK_LIST`,
`SYSTEM_MODAL`, `BOTTOM`, `ALL_SPACES`, `RESERVE_TOP`, `FULLSCREEN`,
`FULLSCREEN_WITH_BAR` and `GRAB_SPACE_KEYS` (they compose, except that
`BOTTOM` excludes `TOPMOST` and `SYSTEM_MODAL`, and a fullscreen flag excludes
the other one and the layers; `SYSTEM_MODAL` is checked and brought into effect
by `modal_sync`, see "System-Modal Windows"; `BOTTOM` is "Desktop Layer"; the
rest are "Spaces"). A change of a fullscreen flag runs `fullscreen_enter` or
`fullscreen_leave`; every other change refits the window (`fit_window`).

The gfx requests reach `handle_ipc_dispatch` through the event loop's default
handler, one entry for the whole request block (`GFX_IPC_CREATE_WINDOW` up to
`GFX_IPC_RESP`), so adding a request takes no slot of the loop's fixed handler
table (`WASMOS_SYS_NATIVE_HANDLER_MAX`, #600); input notifies, the display
presenter's answers and hangups keep handlers of their own.

#### Initialization Sequence

`initialize()` performs these steps in order:

1. Validate `abi_magic`/`abi_version` against `WASMOS_NATIVE_ABI_MAGIC` /
   `WASMOS_NATIVE_ABI_VERSION`; read the process-manager endpoint from the spawn info.
2. Create `g_gfx_endpoint`, initialize `NativeEventLoop`, register IPC handlers,
   initialize the service-watch set.
3. `register_gfx_name()` — send the `gfx` registration as an intent. Its reply
   (`on_register_reply`) signals `proc_notify_ready()`; a refusal ends the process.
4. Start name watches on `fb`, `vt`, `mouse`, `font` and `display`. No peer is
   waited for: each is used from its bind on, in any order (below).
5. `refresh_framebuffer_mapping()` — query `framebuffer_info`, acquire
   `ND_BUFFER_KIND_FRAMEBUFFER` via `xfer_buffer_acquire()` into `g_fb_pixels`,
   retaining `g_fb_buffer_id` for release/re-acquire on mode change. The mapping
   comes from the kernel, not from the `fb` driver; without one the compositor
   serves requests but draws nothing.
6. `ensure_backbuffer_capacity(fb_stride * fb_height * 4)` — acquire an owned
   xfer buffer of `ND_BUFFER_KIND_XFER` for the private backbuffer at
   `g_backbuffer_pixels` (released and re-acquired when a larger one is needed).
7. Initialize pointer to screen center.
8. Enter the event loop.

What each watch does when its name binds, again after a restarted peer binds:

| Peer      | On bind |
|-----------|---------|
| `fb`      | `on_fb_bound`: send `FBTEXT_IPC_GEOMETRY_REQ`, then `QUERY_CAPS_REQ` (logs `[test] gfx compositor handshake ok`), then one `QUERY_MODES_REQ` per mode (at most 256), each from the previous answer; if vt-0 is visible, lock the overlay again and repaint |
| `vt`      | `on_vt_bound`: once slot 0 has been claimed, claim it again. The compositor does **not** subscribe to the keyboard driver: keys arrive as `VT_IPC_KEY_FORWARD`, accepted only from the vt |
| `mouse`   | `on_mouse_bound`: `MOUSE_IPC_SUBSCRIBE_REQ` |
| `font`    | `on_font_bound`: recorded, and applied by the loop between dispatches (`apply_font_peer_change`) |
| `display` | `on_display_bound`: lend the presenter a descriptor buffer READ and report the whole screen |

A peer's `WASMOS_IPC_HANGUP` drops its endpoint, cancels its request in flight and
re-arms its watch (`handle_peer_hangup`).

#### Event Loop

```
while true:
    handled = eventLoopPoll(&ipc_loop, 32)
    handled += eventLoopPoll(&sysfs_loop, 8)   // the sysfs owner's endpoint
    apply_font_peer_change()
    notify_pending_events()              // GFX_IPC_EVENTS_PENDING to owners with events
    if a system-modal window is up and its owner is gone:
        cleanup_orphaned_state()
    if handled == 0:
        ensure_font_title_ready_lazy()   // lazy font open for chrome titles
        prime_title_glyph_step()         // pre-rasterize one title character
        flush_repaint_if_pending()       // flush dirty rect or full repaint
        notify_pending_events()
        every 64 idle passes:
            cleanup_orphaned_state()     // reap windows/buffers with dead endpoints
        select_wait({g_gfx_endpoint, g_sysfs_endpoint}, 100 ms)
    else:
        flush_repaint_if_pending()
```

#### Dirty Tracking and Repaint

Two functions accumulate damage before composition:

- `request_repaint_rect(r)` — unions `r` into `g_dirty_rect`; sets `g_dirty_pending`.
- `request_repaint_full()` — sets `g_dirty_full = true`.

`flush_repaint_if_pending()`:
- If `g_dirty_full`: call `compose_full()` (= `compose_region` over full screen).
- Else: call `compose_region(g_dirty_rect)`.
- Clears `g_dirty_pending`, `g_dirty_full`, `g_dirty_rect` before composing, so a
  repaint requested while composing is kept for the next flush.

#### Composition Pipeline (`compose_region`)

Nothing is composed while `g_overlay_locked` is false (a text slot is visible).
While a system-modal window is up, steps 1-4 are replaced by copying the frozen
backdrop and painting that window.

```
1. fill_rect(region, 0x101820)               // dark-blue desktop background
2. collect all in_use windows → order[]
3. sort order[] by (z, window_id) ascending  // lowest drawn first
4. for each shown window in that order ("Spaces"):
   - clip window rect to compose region
   - a chromed, unmaximized window: blit.saveCorners (what lies under its
     four corner boxes)
   - if current_buffer_id set → draw_window_buffer (blit from the lent surface)
   - else → draw_window_placeholder (solid color)
   - draw_window_chrome (title bar, round close/max buttons, border), its
     fills limited to the clip
   - blit.roundCorners: each corner pixel blended from what was under it, the
     border color along the arc and the window inside it, by coverage
   - draw_window_title_text (after the corners: its font requests poll the
     event loop, where a display mode change can replace the backbuffer)
5. draw_cursor_overlay(region)               // 9×14 pixel arrow cursor
6. blit completed backbuffer[region] → g_fb_pixels[region]  // scanout write
7. display_report(region)                    // flush, where a presenter is bound
```

Step 6 is a row-by-row copy (one block for full-width regions) from `g_backbuffer_pixels` into the
borrowed scanout surface, clipped to the compose region. Only the dirty
region is written to the scanout buffer on each compose cycle.

#### Present Window Logic

`handle_present_window` enforces:
1. `window_id` and `buffer_id` non-zero, both owned by caller.
2. Buffer dimensions ≥ window content dimensions.
3. Buffer attached for this window at its current `generation`, and not already
   another window's current buffer (`GFX.BUSY`); a `NO_CONTENT` window is
   refused `GFX.UNSUPPORTED`.
4. Damage rects: if `damage_count == 0` or the offset is out of range or any rect
   is invalid/out-of-bounds → `request_repaint_full()`.
5. Valid damage rects are translated to screen space and enqueued via
   `request_repaint_rect()`. The damage list must lie within stride x height bytes
   of the surface; libui places it past the pixels, so its damaged presents are
   full repaints (#560).
6. Sets `buffer.state = .acquired` and returns the buffer it replaces as the
   window's current one to `.allocated`, so a client can present a pair of
   surfaces in turn; emits `[test] gfx damage present path ok` on first valid
   damage present.

#### Display Mode Switch (`handle_set_display_mode`)

1. Query `FBTEXT_IPC_QUERY_CAPS_REQ`; reject with `WASMOS_ERR_GFX_UNSUPPORTED` if
   `FBTEXT_CAP_SET_RESOLUTION` is absent.
2. Send `FBTEXT_IPC_SET_RESOLUTION_REQ` with requested width/height.
3. On success: re-call `refresh_framebuffer_mapping()`, rebuild backbuffer
   for the new size, call `request_repaint_full()`. `refresh_framebuffer_mapping()`
   clamps the pointer into the new bounds, refits fullscreen and maximized
   windows and keeps the others on screen.

---

### Font Service Internals (`font_service.zig`)

#### Data Structures

```zig
const loaded_font_t = struct {
    available: bool,
    font_id: u32,
    buffer_id: u32,          // owned xfer buffer holding the TTF font data
    ptr: ?[*]const u8,
    len: usize,
    font_info: stbtt_fontinfo,   // stb_truetype parsed state
    font_info_ready: bool,
    units_per_em: u16,
    ascent: i16,    // design-space, scaled to px at request time
    descent: i16,
    line_gap: i16,
};

const font_handle_t = struct {
    in_use: bool,
    owner_endpoint: u32,
    handle_id: u32,
    font_id: u32,
    px_size: u32,
};
```

Limits: one font slot per `BUILTIN_FONTS` entry, and `RASTER_SCRATCH_BYTES = 4096`:
a run containing a glyph whose bitmap is larger is refused `WASMOS_ERR_FONT_IO`.
The handle table has no fixed size: it lives on the service's native heap and
doubles when every slot is taken.

#### Initialization Sequence

1. Create `g_font_endpoint`, initialize `NativeEventLoop`, register handlers.
2. `svc_register("font", 1)`.
3. `svcLookupRetry("fs.vfs", ...)` up to 64 retries → `g_fs_endpoint`.
4. If fs found: start the font loader and enter the event loop. The loader
   never waits for a reply: every request is an intent on the event loop and
   its answer sends the next. For each `BUILTIN_FONTS` entry it sends
   `FS_IPC_STAT_REQ` (the size), acquires an owned xfer buffer of exactly that
   size, then `FS_IPC_OPEN_REQ`, as many `FS_IPC_READ_REQ`s as the size takes
   and `FS_IPC_CLOSE_REQ`. All of them name one chunk buffer, lent to `fs.vfs`
   R|W once for the loader's life; the font buffer itself is never lent. A file
   shorter than its STAT, or a request unanswered for 10 s, fails that face
   only. Each face is then parsed (`stbtt_InitFont` + `parse_ttf_metrics`) and
   reports `[font] loaded ok` or `[font] load failed` / `[font] stb init
   failed`. A font may be as large as one transfer buffer can be (the kernel's
   per-object bound).
5. After the last face: release the chunk buffer, emit `[font] service ready`
   and `proc_notify_ready()`, so a client the ready signal wakes finds the fonts
   loaded. Without `fs.vfs` the service is ready at once with no font.

#### IPC Handler Contracts

**OPEN_FONT** (`arg0=font_id`, `arg1=px_size 1–256`):
- Allocates a `font_handle_t` slot; returns `handle_id` in `arg1`.
  `WASMOS_ERR_FONT_NO_MEMORY` when the table cannot grow.
- Handle is owner-scoped: `owner_endpoint == req.source`.
- There is no close request. When the client ends, the kernel's
  `WASMOS_IPC_HANGUP` for its endpoint (`arg0`) frees every handle that
  endpoint opened; the release is idempotent, since one client can produce
  several hangups (doc 09, "Peer Hangup").

**GET_METRICS** (`arg0=handle_id`):
- Returns `ascent`/`descent`/`line_gap` as signed `i32` scaled to `px_size`.
- Scaling: `(design_value * px_size) / units_per_em`.

**MEASURE_GLYPH** (`arg0=buffer_id`, `arg1=offset`, `arg2=size`, `arg3=borrow_id`):
- Reads the descriptor and its UTF-8 run out of the CALLER's buffer, lent READ,
  and calls the stb measure APIs.
- Returns `arg1=pack(w,h)`, `arg2=pack(x0,y0)`, `arg3=advance_x`.

**RASTER_GLYPH_INTO** (same message shape as MEASURE):
- The descriptor additionally names the caller's mask buffer and borrow; the
  service maps that borrow and rasterises straight into it.
- Each glyph is one stb_truetype operation on a bump arena that is rewound
  before it, so the arena bounds one glyph, never the string. A glyph it cannot
  hold is left blank in the mask, and the first such glyph of a boot is reported
  as `[font] raster arena exhausted`.
- No write-back: the borrowed mapping IS the caller's frames.
- Returns same layout as MEASURE_GLYPH.

---

### libui Toolkit (`src/libui/include/wasmos/libui.h`)

Retained component tree for WASM apps. The tree is laid out and rendered on
every dirty frame.

#### Component Types

```c
typedef enum {
    UI_COMPONENT_NONE        = 0,
    UI_COMPONENT_PANEL       = 1,
    UI_COMPONENT_ROW         = 2,
    UI_COMPONENT_LABEL       = 3,
    UI_COMPONENT_BUTTON      = 4,
    UI_COMPONENT_CHECKBOX    = 5,
    UI_COMPONENT_TEXT_INPUT  = 6,
    UI_COMPONENT_SCROLL_VIEW = 7,
    UI_COMPONENT_LIST_VIEW   = 8,
    UI_COMPONENT_TREE_VIEW   = 9,
    UI_COMPONENT_DROPDOWN    = 10,
    UI_COMPONENT_MENU_BAR    = 11,
    UI_COMPONENT_MENU_ITEM   = 12,
    UI_COMPONENT_BREADCRUMB  = 13,
    UI_COMPONENT_CANVAS      = 14,
    UI_COMPONENT_SLIDER      = 15
} ui_component_type_t;
```

#### Context and Component

```c
typedef struct ui_context {
    /* abridged: endpoints, window id, the surface pair, font state, the event
     * loop and pump, text cache, faces, focus and pointer state, dirty flag */
    int32_t next_component_id;
    ui_component_t *components;
    int32_t component_count;
    int32_t component_capacity;
} ui_context_t;
```

Initial capacity: `UI_COMPONENTS_INITIAL_CAP = 16`.

#### Event model: one endpoint, one loop, no blocking

A libui window never waits for a reply. `ui_context_t` holds a
`wasmos_sys_event_loop_t` whose receiver is the window's event endpoint: the
compositor's `GFX_IPC_EVENTS_PENDING` arrives there, and every request libui
makes (compositor and font service, the event fetches included) is sent from
it as an intent, so a reply finds its continuation by request id. The
window's event pump (`wasmos_gfx_events_t`, `wasmos/gfx_events.h`) answers a
notification with `GFX_IPC_FETCH_EVENTS` into an event buffer the window owns
and hands each fetched record to `ui_loop_handle_event` ("Event Delivery"). An app registers its own handlers and sends its own requests on the
same loop (`ui_loop(ctx)`); the explorer's filesystem and process-manager
traffic and the menu bar's window list run there.

**Several windows** share one endpoint and one loop through a `ui_app_t`
(`ui_app_init(app, proc_endpoint)`, then `ui_app_open(app, ctx, w, h, flags,
on_ready, user)` per window): the app finds the `gfx` and `font` services once
and announces the process ready once, every window's requests go out from the
app's endpoint, and the app's one event pump hands each fetched event to
the window it names in `window_id` ("Event Delivery"), or to the window owning the
menu popup it names; a hangup reaches every window. `ui_app_pump(app)` handles
what the app's loop has queued and repaints every window without parking, the
caller owning the wait; `ui_app_loop(app)` is where the app adds its own
handlers. `ui_app_open_menu_bar` and `ui_app_open_desktop` open the app's
menu bar and desktop: the display's width (and for the desktop its height),
asked for with `GET_DISPLAY_INFO`, at the top-left, flagged `TOPMOST` or
`BOTTOM` with `NO_CHROME | NO_TASK_LIST`. `ui_destroy` closes one window, which
leaves the app's list. A window opened with `ui_open` keeps its own endpoint
and loop. The Zig and
AssemblyScript bindings expose the one-window form only.

**Menu popups** (`libui_menu_item.h`) are compositor windows of their own, each
a small state machine on the same loop: CREATE_WINDOW (from the event
endpoint, so the popup's events reach the loop), SET_WINDOW_FLAGS with
INVISIBLE, MOVE_WINDOW, GET_SURFACE_SPEC, ATTACH_SURFACE, then paint and
present; the first successful present reveals the popup and, for a top-level
menu, focuses it. A close hands the popup's window and surface to a teardown
record (DESTROY_WINDOW, DETACH_SURFACE, release) and the item can open again at
once; a close while the popup is still opening takes effect at its next reply.
Destroying a menu item cancels the requests still in flight for its popup.
A row may carry an icon (`ui_menu_item_set_icon`: a `UI_ICON_*` value or a
vector icon), drawn 16 px square at the row's left; the labels of a popup
with any icon start past that column. A row may also carry a badge
(`ui_menu_item_set_badge`), drawn 16 px square at the row's right end, left
of the sub-menu arrow when the row has one.

A **context menu** is a MENU_ITEM never appended to the tree, opened at a
point of the window by `ui_menu_popup(ctx, menu_id, x, y)` (window
coordinates, where a pointer event puts the pointer). Its popup first asks
GET_WINDOW_POSITION and GET_DISPLAY_INFO, which turn the point into a screen
position, then opens like a bar item's, with the focus. A popup is kept on
the display once its size is known (a menu-bar or desktop window learns it as
it opens, a context menu as it is placed): a sub-menu that would cross the
right edge opens left of its row, a context menu that would cross the bottom
opens upward, and other overflow is shifted back. A menu closed while it is
being placed never opens, and a refused step leaves it closed.
`ui_menu_popup_rect` says where a popup is once it shows. A menu whose
entries change is rebuilt with `ui_component_remove_children` (which frees the
removed components' data and slots, ending their popups, and clears the
window's references to them) and `ui_menu_item_add_item`; a removed
component's slot is reused, its id never.

- `ui_open(ctx, proc_endpoint, w, h, on_ready, user)` /
  `ui_open_menu_bar(ctx, proc_endpoint, on_ready, user)` — zero the context,
  create the root at once, and start opening: await the `gfx` and `font` names
  (name watches), `CREATE_WINDOW` (the menu bar first asks for the display
  width and afterwards sets its flags and position), the surface exchange, and
  `OPEN_FONT`, each step the continuation of the previous reply. `on_ready`
  reports `WASMOS_ERR_NONE` or the failing step's code.
- `ui_run(ctx)` — repaint when dirty and park on the loop until the window
  closes, then destroy it through the loop.
- `ui_pump(ctx)` — handle what is queued and repaint without parking, for an
  app with its own outer wait (workbench's clock tick, gfx_smoke's raw windows).
- `ui_loop_drain(ctx)` — lay out, render and send `PRESENT_WINDOW` as an
  intent; at most one present is in flight. A present refused for want of room
  (`WASMOS_FULL` from the compositor's queue, or every intent slot of the
  window's loop pending) stays owed and is sent again on a later pass, the
  loop's wait shortened to 20 ms while any of its windows owes a frame (an app
  that owns its wait sends it on its next pump); a present refused for any other
  reason ends `ui_run` with that status.
- `ui_window_set_title(ctx, title)` — records the title; it is sent once the
  window exists, the latest one only.
- `ui_destroy(ctx)` — release everything without waiting.

**Surface exchange and double buffering.** A window has a PAIR of surfaces.
The first pair and every resize run one chain: `GET_SURFACE_SPEC`, then for
each surface acquire + lend READ + map and `ATTACH_SURFACE`. libui draws a
frame only into the back surface (`buffer_id` / `mapped_base`), the one the
compositor is not showing, presents it, and swaps the two when the present
succeeds; a frame held back for missing text is never seen. Without a second
surface (it could not be acquired, mapped or attached) the window draws into
its one surface. The pair a resize replaces is detached once a present of a
successor succeeds (DETACH is refused while a surface is current) and released
when the DETACH is answered. A resize arriving mid-chain is applied when the
chain ends. A resize the compositor applied between the spec and the attach
makes the attach refused (`GFX.INVALID`, the surface is smaller than the window
now is): a refused resize keeps the current surface and the chain runs again
for the new size, and a refused first surface asks for the spec again (up to
`UI_SURFACE_REFUSALS_MAX` times) instead of failing the open. Menu popup
windows still draw into their one surface.

**Text: the run cache** (`libui_text.h`). Layout and drawing read only a
per-window cache of rendered runs keyed by (font handle, UTF-8 string): metrics
plus an owned copy of the coverage mask. A missing run is queued and drawn as
nothing (width 0) that frame. The queue is fetched one run at a time —
`MEASURE_GLYPH`, then `RASTER_GLYPH_INTO` for a run with ink — through the
window's two lent scratch buffers; a finished run marks the window dirty.
Ready runs are evicted least-recently-drawn first beyond the window's
budget, `UI_TEXT_CACHE_BYTES` (256 KiB) unless the app sets a smaller one with
`ui_set_text_cache_budget` (an app whose heap is small); a refused run is kept as failed and not
retried. A frame that drew missing text is held back for up to
`UI_TEXT_HOLD_TICKS` (100 ms) so labels do not flash in, then presented with
what it has. Text is placed on a baseline: `ui_draw_text_in(face, x, y)` takes
the top-left of a line as tall as the face's size, the pen starts at x on the
baseline the face's ascent below y (asked for with `GET_METRICS`; for the
window's own font while the window opens), and each run's mask goes at its own
bearing from there, so runs drawn at one y in one face line up whatever their
letters.

**Faces.** A window draws in its own font (Roboto at `font_px`, 14 or 13 on
the menu bar) and in any number of other faces: one `ui_font_face_t` per
`(FONT_ID_*, size)`, which is one handle at the font service and one key in
the run cache, so text in several faces shares the cache. A face is created on
first use (`ui_font_face`) and opened with `OPEN_FONT` and then `GET_METRICS`
(its own ascent) as intents, once the window's own font is open; text in it
counts as missing until both are answered. A face the service refuses draws
in the window's own font. Face records live until `ui_destroy`, so an app may
keep the pointer. Each component may name a face, `ui_component_set_font(ctx,
id, font_id, px)`, either part 0 to take it from its parent and past the root
from the window's font (`ui_component_face`); on the root it sets the face of
the whole window. Every kind draws, measures and centres its text in its
component's face (`ui_draw_text_in`, `ui_measure_text_in`, `ui_face_px`,
`ui_face_ascent`), so a monospaced grid, a proportional tab strip and
monospaced code in a list can share one window. `ui_draw_text_clip` and
`ui_measure_text_width` are the window's own font.

**Icons.** `ui_draw_icon(ctx, icon, x, y, size_px, color, clip)` draws a
`UI_ICON_*` codepoint (`libui_icons.h`) as a run of the icon font through the
same cache, in the face `FONT_ID_ICONS` at that size. An icon face needs no
metrics (an icon is centred by its ink box) and does not fall back to the
window's font; until the face and the glyph are in, the frame counts a miss
like missing text. The glyph's ink box is centred in the `size_px` square.

**Badges.** A badge is a mark over an icon's corner or beside a menu row that
says something about what the icon stands for; today, package trust
(10-capability-and-policy.md, "Signed Packages"). `UI_BADGE_UNVERIFIED` is an
open padlock in amber (no trusted key signed the package: unsigned, or let
start with `trust allow`); `UI_BADGE_ALTERED` is a padlock struck through in
red (signed, but verified by no trusted key; the process manager refuses to
start it).
Each is made of icon-font glyphs ringed by a one-pixel dark outline, so it
reads over any icon and background, and is drawn only once all its glyphs are
fetched. `ui_draw_badge(ctx, badge, x, y, size_px,
clip)` draws one in a square; `ui_draw_icon_badged` draws an icon and then the
badge over its bottom-right corner (`ui_badge_corner`: 40% of the icon's edge,
at least 10 px, at most the icon), and draws the badge even when the icon fails, so what it marks
is never hidden. Row views take one per row (`ui_component_list_set_badge`).

**Vector icons.** Values with `UI_ICON_SVG_BIT` set name SVG or TinyVG icons
registered with the window through the opt-in header `wasmos/libui_svg.h`,
which draws them with nanosvg (`libs/nanosvg`); an app that includes it links
`-lnanosvg`, plus `-ltinyvg` when it registers TinyVG, and libui itself never
references either. `ui_icon_register_svg(ctx, bytes, len, flags, &icon)`
parses the document once and returns `UI_ICON_SVG_BIT | index` (indices from
0, in registration order, valid until `ui_destroy()`), or
`WASMOS_ERR_UI_SVG_INVALID` when nanosvg finds no sized image with a shape.
`ui_icon_register_tvg` does the same for a TinyVG document
(`src/shared/tinyvg`, specification revision 1.0), which it decodes into the
nanosvg image an SVG would parse into, so both formats share one table, cache
and rasterizer; `WASMOS_ERR_UI_TVG_INVALID` when the decoder refuses it or it
draws nothing. `ui_icon_register_asset(ctx, format, ...)` picks between the
two by a package asset's format. The decoder draws what the TinyVG reference
renderer draws, within anti-aliasing (`tests/unit/test_tinyvg.c` compares it
with the reference's renders of the TinyVG example files): even-odd fills,
round caps and joins, lines at least 0.7 units wide, line widths tapering
along a path instruction, and gradients interpolated in linear light.
Translucent colors composite in sRGB as SVG's do, where the reference
renderer composites in linear light (the specification leaves it open), so
there a translucent shape over another draws slightly lighter. The
first registration installs the backend in
the context's `svg_draw` / `svg_free` hooks; from then on every place that
takes a `UI_ICON_*` value takes a vector icon too, and `ui_draw_icon` hands it
to the backend. An icon is fitted to the `size_px` square (larger side,
centred; at most `UI_SVG_MAX_PX`, 4096, else `WASMOS_INVAL`) and rasterized
once per size. A window keeps its rasters within `UI_SVG_CACHE_BYTES` (4 MiB;
a tinted raster holds one coverage byte per pixel): a raster that would exceed
it first drops the others, which are made again when next drawn. Drawing sends
no request, so a vector icon is on screen in the first frame that draws it.
With `UI_SVG_TINT` the icon's coverage is drawn in the caller's color, as a
font icon is (for monochrome symbols, whose `currentColor` nanosvg does not
resolve); without it the SVG's own colors and opacity are drawn. A
`UI_ICON_SVG_BIT` value the window did not register is
`WASMOS_ERR_UI_ICON_UNKNOWN`. nanosvg draws paths, basic shapes, solid fills,
strokes and gradients, and skips text, `<use>`, CSS, clip paths, masks and
filters; the packer refuses an SVG icon asset that uses any element outside
what it draws, and packs one TinyVG draws the same as TinyVG (doc 13, "App
Manifest").

**Styling.** Every component has a corner `radius`: the render pass fills a
rounded component's background, and draws its border as a ring, in that shape
(`ui_fill_round_rect_clip`, corners anti-aliased against what the parent
painted); TEXT_INPUT, DROPDOWN and SCROLL_VIEW paint their own square field
over it and stay square for now. A BUTTON may carry an icon and a hover fill
(`ui_component_set_button_icon`); the icon and label are centred together, and
the button under the pointer is filled in `hover_bg`. LIST_VIEW and TREE_VIEW
share one row machinery (`libui_rows.h`) configured by a `ui_row_style_t`:
row height, flat or striped rows, rounded selection and hover fills, an icon
column (`ui_component_list_set_icon`, with a badge over each icon's corner by
`ui_component_list_set_badge`), and colors. A zeroed style is the
classic look, so an unstyled view is unchanged; `ui_row_style_modern()` is the
flat preset. A list view may define columns (`ui_list_view_set_columns`): a
header row that does not scroll, and each item split at `\t` into one cell per
column, fixed-width or sharing the rest, left- or right-aligned. Rows outside
the viewport are not drawn, so a long list fetches text only for what is
visible. Hover follows the compositor's motion events; no event marks the
pointer leaving the window, so losing focus clears it. A row view may report a
single click (`ui_component_set_list_view_select_action`, activation stays the
double click), keep no selection (`style.keep_unselected`), and have one row's
text replaced without losing its selection, scroll or icon
(`ui_component_list_set_item`), and an app selects a row itself with
`ui_component_list_select`, which scrolls it into view and fires nothing. A BREADCRUMB (`libui_breadcrumb.h`) draws an
absolute path as clickable segments -- the root as an icon, each component as
its name, chevrons between -- reports the clicked segment's level, and keeps
the root and the deepest segments, with an ellipsis, when the path is wider
than the component.

**Canvas** (`libui_canvas.h`). A CANVAS is a component whose content the
application paints: `ui_component_set_canvas(ctx, id, paint, key, user)`. The
render pass calls `paint` with the canvas's bounds and a clip narrowed to them,
so nothing it draws lands outside the canvas; it draws with `ui_canvas_fill`,
`ui_canvas_blit` and the text helpers, in any of the window's faces.
`ui_canvas_blit` copies an image the application rendered itself (four bytes
per pixel, premultiplied, RGBA or the surface's own BGRA order) into the
surface inside the clip, replacing what is there rather than blending; such an
image may come from `libvector.wlp` (`wasmos/libvector.h`, antialiased paths,
gradients and text; [Dynamic Libraries](41-dynamic-libraries.md)), whose
premultiplied RGBA pixels it takes as they are (`examples/c/vello_anim`). A
canvas has no border or padding by default and lays out no children. A pointer callback
(`ui_component_set_canvas_pointer`) hears every pointer gesture over the
canvas -- press, release, click, double click, drag -- with canvas-relative
coordinates, before libui's own handling of it. Keyboard focus goes to any kind
that takes keys (CANVAS, TEXT_INPUT, DROPDOWN), on a click or through
`ui_component_focus(ctx, id)` (0 clears it); a focused canvas's `key` callback
receives each pressed key as libui's key code (the code point in bits 0..23,
the scancode in bits 24..31; `ui_key_char`, `ui_key_scancode`). A click on a kind
that takes no keys clears focus, unless the window named a default with
`ui_component_set_default_focus(ctx, id)`: that component takes focus instead,
so a window with one keyboard target (the terminal's grid) keeps the keyboard
wherever it is clicked.

**Frame accounting.** `presented_frames` counts frames the compositor
accepted; `frames_sent` numbers every frame sent and `complete_frame` is the
number of the latest accepted frame that drew all its text, so a change made
before frame N is on screen with its text once `complete_frame >= N` (explorer
`-v` reports on that).

**Slider** (`libui_slider.h`). A SLIDER is a horizontal value in 0..max
(`ui_slider_set_range`). A press moves the knob to the pointer and captures
the pointer until the release -- a kind with a `handle_pointer_drag` op
receives every move while the button is down, wherever the pointer is --
and Left, Right, Home and End step it when focused. Its change callback
reports `final = 0` while dragging and 1 on the release or a key, so an app
can follow the knob and act once. `ui_slider_set_value` is the app's own
setter: it reports nothing and is ignored while the user drags, so a value
the app keeps updating (a playback position) never fights the pointer.

**Text input** fires its submit action (`ui_component_set_submit_action`) on
Enter; the field stays unclickable, so a click only focuses it.
`ui_component_get_text` reads it.

**Window requests.** `ui_open_with_flags` sets window flags before anything
is shown (a dialog opened INVISIBLE); once the window exists,
`ui_window_set_flags`, `ui_window_set_parent` (see "Transient Windows") and
`ui_window_focus` send the request as an intent, in order.

#### Other API functions

- `ui_loop_handle_event(ctx, ev)` — the event dispatcher (key, pointer, resize,
  close) behind the window's event pump.
- `ui_mark_dirty(ctx)` — schedule a repaint.
- `ui_window_locate(ctx, cb, user)` — ask GET_WINDOW_POSITION for the window;
  `cb` hears the status and the screen position of the content's top-left
  pixel. One question at a time.
- `ui_component_list_row_rect(ctx, id, index, &rect)` — where row `index` of
  a LIST_VIEW or TREE_VIEW is in the window (scroll applied), the inverse of
  what a press resolves to a row.
- `ui_measure_text_width(ctx, text)` / `ui_draw_text_clip(ctx, x, y, text,
  color, clip)` / `ui_draw_icon(...)` — read the run cache.

Scroll/list views support drag-based vertical scroll with clipped viewport
composition. Text inputs handle printable characters and backspace. Button
click callbacks are registered via `ui_button_click_cb_t`.

Font buffers are released and re-acquired on growth, so no id is stranded.

---

### Graphical Terminal (`src/utils/terminal/`)

`terminal` is an ordinary libui client whose window hosts a shell. The shell
does not run in the window: it stays on a vt **pseudo slot** whose master is
the terminal. The vt keeps the slot's line discipline and passes the slot's
output on as bytes; the terminal runs the emulator, a libterm.wlp terminal
(`wasmos/libterm.h`, through `libterm.zig`), with its screen and scrollback.
The slot protocol is doc 19, "Pseudo Slots"; this section covers the terminal
as a gfx client and a libterm host.

- **Link set.** The terminal is a fixed-layout Zig main module (doc 41,
  "Consumers in Other Languages") that names `libc.wlp` and `libterm.wlp`;
  libui and its shim are compiled in, the shim without an allocator of its own
  (`WASMOS_LIBUI_SHIM_LIBC_WLP`), so the terminal, libui and libterm share
  `libc.wlp`'s heap.
- **Window.** One libui window: a root panel padded by 8 pixels around a
  canvas. The canvas is the window's only keyboard target and its default
  focus (`setDefaultFocus`), so a click on the padding keeps the keyboard on
  the grid.
- **One loop.** Every exchange -- compositor, font service, vt, process
  manager -- is an intent on the window's own endpoint; nothing waits for a
  reply. The session starts from the window's first `ready`: open the slot,
  attach the output stream (`VT_PTY_STREAM`), set the slot's window size
  (`VT_PTY_WINSIZE`), spawn `cli.wap` pinned to the slot.
- **Output.** The terminal owns a 64 KiB byte ring, initialised as its
  consumer and lent to the vt READ|WRITE, and a notification endpoint granted
  to the vt and watched as a doorbell of the window's loop. Each ring drains
  the ring into the terminal (`wasmos_term_input`) and marks the window dirty;
  a drain that finds the vt waiting for room rings the vt's endpoint (doc 19,
  "Backpressure").
- **Paint.** The paint callback draws the terminal's view
  (`wasmos_term_draw`): per row, the background in runs of one drawn colour,
  then per cell its glyph in the face of its style (`STYLE_FONTS`; regular
  is `FONT_ID_ROBOTO_MONO` at 16 px) and its underline and strike, then a
  block cursor while the program shows it, the glyph under it in the cell's
  background colour. Colours and attributes are drawn as "Cell Rendering"
  specifies (`grid.colors`). One glyph per cell keeps the window's text
  cache at one small run per distinct character.
- **Geometry.** The grid is the whole cells the canvas holds, at most 160 x 64.
  A paint that finds a different fit -- after a resize, or once the face's
  measured advance replaces the estimate the window opened with -- resizes the
  terminal (`wasmos_term_resize`) and sets the slot's window size
  (`VT_PTY_WINSIZE`, one request in flight, the latest size sent after it), so
  a program on the slot reads the new size with `VT_IPC_GET_WINSIZE_REQ`. A
  size the terminal cannot take keeps the current grid until the canvas
  changes again. A program is not told that the size changed (#425).
- **Keys.** A `GFX_EVENT_KEY` becomes bytes (`keys.zig`): the cursor and
  editing keys through the terminal (`wasmos_term_key`), which encodes them
  as the program's modes ask (`ESC O A` for Up under DECCKM, the xterm
  modified forms with Shift or Ctrl); Ctrl+key as its control byte; anything
  else as the decoded character in UTF-8. They join the terminal's own answers to the
  program (device attributes, cursor reports) in one queue fed to the slot
  with `VT_PTY_INPUT`, one request in flight, from the moment the stream is
  attached. The answers are master input like typed keys and pass through
  the slot's line discipline, as on a Unix pty (doc 19, "Pseudo Slots").
- **Scrollback.** The terminal keeps 1000 lines that scrolled off its screen.
  Shift+Page Up/Down page the view into them by a screen less one line, and
  `GFX_EVENT_WHEEL` moves it three lines a notch; the view counts lines back
  from the live screen and stops at the oldest line kept. A key that types
  returns to the live screen.
- **End.** The session ends when the shell exits (`PROC_IPC_CHILD_EXITED`),
  when the compositor sends `GFX_EVENT_CLOSE_REQUEST`, or when the compositor,
  the font service or the vt goes away. The terminal logs the cause, sends
  `VT_PTY_CLOSE` -- which hangs up the shell -- and closes the window.

---

### Security Invariants

Window and buffer operations reserved to the owner check `same_owner` before
mutation: the request's source endpoint must belong to the process that owns
`owner_endpoint`. A violation returns `WASMOS_ERR_GFX_PERMISSION`; the markers
below are logged once per compositor run:

| Scenario                                     | Marker                               |
|----------------------------------------------|--------------------------------------|
| Non-owner destroys/resizes/presents a window | `[test] gfx window owner deny ok`    |
| Non-owner presents a buffer                  | `[test] gfx buffer owner deny ok`    |
| Successful handshake with framebuffer        | `[test] gfx compositor handshake ok` |
| First valid damage-rect present              | `[test] gfx damage present path ok`  |

Buffer generation tracking: `buffer.bound_window_generation` is validated
against `window.generation` at present time. A buffer bound to a window
before resize is rejected after the resize increments `generation`.

---

### Structural Invariants

1. **IPC carries only control; pixels go through a transfer buffer.** The GFX
   IPC message fields carry `buffer_id`, `borrow_id` and `damage_count` — never
   raw pixel data. The surface is acquired by the CLIENT, which lends it READ to
   the compositor; the compositor maps that borrow and never owns the storage.

2. **Backbuffer before scanout.** The compositor always renders into
   `g_backbuffer_pixels` first, then copies only the compose region to
   `g_fb_pixels`. This prevents partial-frame scanout artifacts.

3. **One current buffer per window, read on every composite.** A buffer is
   `.acquired` exactly while it is some window's current buffer; presenting
   another buffer to that window releases it back to `.allocated`, and a
   buffer that is a different window's current one is refused. The compositor
   reads the current buffer whenever it composites anything, not only at a
   present, so a client must never draw into it: it draws into a second
   surface and presents that (libui does).

4. **Overlay lock gates text plane, VT-driven.** The compositor locks the
   overlay once at startup (first window) with `FBTEXT_IPC_GFX_OVERLAY_REQ(1)`;
   thereafter the VT drives ownership via `VT_IPC_VIS_NOTIFY` — the compositor
   suppresses VT text rendering and owns the scanout surface exclusively only
   while vt-0 is the visible slot, and stops drawing (relinquishes) when a text
   slot is shown.

5. **Font handles are owner-scoped.** Every `OPEN_FONT` records
   `owner_endpoint`; `GET_METRICS`, `MEASURE_GLYPH` and `RASTER_GLYPH_INTO`
   reject requests from non-owner endpoints with `WASMOS_ERR_FONT_PERMISSION`.

6. **Runtime input recovery survives event floods.** The vt and mouse endpoints
   follow service-name watches answered on the event loop, so a late or restarted
   service is subscribed to again on its bind, not at idle housekeeping, and
   continuous client traffic cannot starve it.

7. **Orphan cleanup remains idle-triggered.** Every 64 idle passes (and at once for
   the owner of a system-modal window),
   `cleanup_orphaned_state()` checks whether window and buffer owner endpoints
   are still alive (`endpoint_alive`) and reclaims slots for dead owners.
   This handles app crashes without explicit
   `DESTROY_WINDOW`/`DETACH_SURFACE`.
