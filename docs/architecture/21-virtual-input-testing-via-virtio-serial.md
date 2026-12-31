## Virtual Input Testing via Virtio-Serial

> **Documentation status: Mixed reference and proposal.** The driver (the
> kernel-log port, named ports and their protocol), keyboard, mouse, and input
> subscription sections describe the source. "Virtual Input Injection Design" is
> a proposal: no virt-input service reads its commands from a named port yet.

This document describes the virtio-serial driver -- the kernel-log port and the
named-port protocol a guest program uses to exchange bytes with the host -- the
keyboard and mouse driver IPC contracts, the compositor's and vt's input
subscription model, and the design for the not-yet-implemented virtual input
injection layer that would sit on top of those contracts.

---

### What Is Implemented

| Component                                        | State           | Source                                           |
|--------------------------------------------------|-----------------|--------------------------------------------------|
| Virtio-serial kernel-log port (port 0 transmit)  | Implemented     | `src/drivers/char/virtio_serial/virtio_serial.c`      |
| Virtio-serial MULTIPORT, named-port receive/transmit, protocol | Implemented | `src/drivers/char/virtio_serial/virtio_serial.c`, `virtio_serial` in `abi/opcodes.yaml` |
| Named-port echo client (test probe)              | Implemented     | `examples/c/vserial_echo/vserial_echo.c`         |
| Device manager match rule for virtio-serial      | Implemented     | `scripts/system/devmgr/rules/default.<arch>.rules`      |
| PS/2 keyboard driver (IRQ-driven + polling)      | Implemented     | `src/drivers/input/keyboard/keyboard.ts`               |
| PS/2 mouse driver (IRQ-driven + polling)         | Implemented     | `src/drivers/input/mouse/mouse.ts`                     |
| virtio-input keyboard + mouse driver (aarch64)   | Implemented     | `src/drivers/input/virtio_input/virtio_input.c`        |
| Compositor mouse subscription                    | Implemented     | `src/services/gfx_compositor/gfx_compositor.zig` |
| vt keyboard subscription                         | Implemented     | `src/services/vt/vt_main.c`                      |
| Python QEMU test framework, named host ports     | Implemented     | `scripts/qemu_test_framework.py` (`vserial_ports`) |
| Virt-input service (protocol parser + injection) | **Not started** | —                                                |

---

### Virtio-Serial Driver

**Source**: `src/drivers/char/virtio_serial/virtio_serial.c`

One driver instance drives one virtio console (`1AF4:1003` transitional,
`1AF4:1043` modern) over the virtio 1.x transport, through its BAR 4 window.
It negotiates `VIRTIO_CONSOLE_F_MULTIPORT` when the device offers it and runs
one event loop: kmsg notifications, interrupt events, client requests and the
pci-bus exchanges are messages on its service endpoint, and the device's queues
are serviced after every turn of the loop. No exchange with another process
waits for its answer.

#### The kernel-log port

Port 0 carries the kernel log ([Virtual Terminal](19-virtual-terminal.md),
kernel-log port): the driver follows the kmsg ring, replays it from the oldest
retained byte and writes every new record to transmitq0. It writes from
DRIVER_OK on, before the control handshake: QEMU's virtconsole is
host-connected from realize and delivers transmitq0 whatever the control state
(`handle_output` checks only that the port exists and its host side is open),
so the replay loses nothing to the handshake. Without MULTIPORT the device has
port 0 alone and the kernel log is written the same way. A chunk of log is
staged only once a transmit buffer is free, so a full queue leaves the rest in
the ring until the next turn.

#### Queues and the control protocol

Queues follow virtio 1.2 §5.3.2: receiveq0 0, transmitq0 1, control receiveq 2,
control transmitq 3, and port n ≥ 1 receiveq 2(n+1) and transmitq 2(n+1)+1. The
driver reads `max_nr_ports` from the device configuration and sets up every
queue the device has before DRIVER_OK, all rings in one pinned region sized from
`max_nr_ports` (8 entries per port queue). receiveq0 stays unconfigured: the
console is never read (#1275).

The control queue carries `struct { le32 id; le16 event; le16 value; }`. The
driver posts its control receive buffers before DRIVER_OK -- QEMU drops a
control message it has no buffer for -- then sends DEVICE_READY, answers each
DEVICE_ADD with PORT_READY, records PORT_NAME (the name follows the header in
the same buffer and ends at the first NUL or at the end of the message --
the spec sends no NUL, QEMU 8.2 appends one -- up to `VIRTIO_SERIAL_NAME_MAX`
= 248 bytes),
CONSOLE_PORT and the host side's PORT_OPEN. A port is answered PORT_READY(1)
when the driver can use it -- port 0 with its transmit queue, any other port
with both its queues -- and PORT_READY(0) otherwise (§5.3.6.1). CONSOLE_PORT is
answered with PORT_OPEN(1), as §5.3.6.2 requires; the console's guest side stays
open. A named port gets PORT_OPEN(1) when a client opens it and PORT_OPEN(0)
when the client closes it or ends. Owed control messages are flags per port, so
a client opening and closing faster than the device answers coalesces into the
last state. A message for an id past `max_nr_ports`, which the device must not
send, has no entry and is dropped. RESIZE is ignored (#1275).

DEVICE_REMOVE clears everything owed to the port. A client holding it keeps the
handle: what it has waiting is answered `PORT_REMOVED`, and so is every request
after, until the client closes the handle, ends, or the device adds the id
again. A DEVICE_ADD for an id is a new port: the handle of a client still
holding the old one names nothing from then on (`BAD_HANDLE`), and the port
opens to the next OPEN by name.

#### Receive and transmit

A named port's buffers -- one pinned page of four 1 KiB receive buffers and one
of two 2 KiB transmit buffers -- are allocated the first time a client opens the
port and kept for it (`region_alloc` has no free); the receive buffers stay
posted from then on. QEMU fills them only while the guest side is open. A
filled buffer stays the driver's until READs have taken all its bytes, so a
client that stops reading leaves the device without buffers and the host is held
back (QEMU stops reading the chardev) rather than bytes being dropped. Bytes
that arrive while no client holds the port go straight back to the device.

Transmit buffers are never shared between ports. transmitq0 has the kernel
log's sixteen 4 KiB buffers to itself, and a WRITE takes one of its own port's
two buffers. A host side that stops reading holds its port's buffers in the
device and defers that port's WRITEs; the kernel log and every other port go
on.

#### Interrupts

One MSI-X vector (table entry 0) serves the control receive queue and every port
receive queue, bound through pci-bus with loop intents (`PCI_IPC_MSI_QUERY`,
`PCI_IPC_MSI_BIND`). Without MSI-X the driver asks pci-bus to arm INTx
(`PCI_IPC_INTX_ENABLE_REQ`) and routes the line to its endpoint; every
assertion is acknowledged (ISR read, `irq_ack`), since a PCI INTx line can be
shared with another function. Transmit queues raise nothing
(`VIRTIO_MSI_NO_VECTOR`, and the avail-ring hint for INTx): completions are
reclaimed when a buffer is needed, and a full queue is retried on a 10 ms loop
tick. A device with neither interrupt kind is polled every 50 ms.

#### The named-port protocol

Clients find the driver by its service name `virtio-serial` (a name await,
`wasmos_sys_svc_await_start`). The process manager binds the name, and tells
its watchers, before it answers the driver's registration, so a request can
arrive first; the driver serves every request unless the answer was a refusal
-- a refused instance's endpoint was never bound to the name. Every request
carries a
`virtio_serial_request_t` (`wasmos_driver_abi.h`) in a transfer buffer the
client owns and has lent to the driver: `arg0 = buffer_id`, `arg1` = the
descriptor's byte offset, `arg2` = its size. The bytes an operation moves sit
in the same buffer at the descriptor's `data_offset`. The driver checks the
grant with `xfer_buffer_lent_by` against the sender's context before it reads
or writes the buffer, and refuses a descriptor or data range outside the
buffer's capacity (`xfer_buffer_size`) when it takes the request, so no copy
fails halfway for its range.

| Opcode  | Constant                       | Buffer rights | Reply (`VIRTIO_SERIAL_IPC_RESP`)                          |
|---------|--------------------------------|---------------|-----------------------------------------------------------|
| `0x830` | `VIRTIO_SERIAL_IPC_OPEN_REQ`   | READ          | `arg0` = handle, `arg1` = host side open (1) or not (0)   |
| `0x831` | `VIRTIO_SERIAL_IPC_READ_REQ`   | READ, WRITE   | deferred until bytes arrive; `arg0` = bytes written (≥ 1) |
| `0x832` | `VIRTIO_SERIAL_IPC_WRITE_REQ`  | READ          | deferred while the port's transmit buffers are the device's; `arg0` = bytes taken (≤ 2048) |
| `0x833` | `VIRTIO_SERIAL_IPC_CLOSE_REQ`  | READ          | `arg0` = 0                                                |

Failures answer `VIRTIO_SERIAL_IPC_ERROR` (`0x8BF`) with `arg0` = a packed
`WASMOS_ERR_VSERIAL_*` code (`abi/errors.yaml`, domain `vserial`), or the
`xfer_buffer` / `dma` code of the step that failed:

- OPEN: `NO_MULTIPORT` (the device has no named ports), `NO_SUCH_PORT`,
  `CONSOLE_PORT` (port 0 and any port marked CONSOLE_PORT carry the kernel log
  and are never opened by clients), `PORT_IN_USE` (one client per port, and a
  closed port waits for the answers owed to its last client);
- READ / WRITE: `BAD_HANDLE` (not a port the sender holds), `BUSY` (one READ
  and one WRITE per handle may be outstanding, until its answer is delivered),
  `NOT_CONNECTED` (a WRITE while the host side is closed, which the device would
  discard), `PORT_REMOVED`, `CLOSED` (the handle was closed while the request
  waited);
- any: `BAD_REQUEST`, `NOT_LENT`, `NOT_SERVING`.

A deferred answer -- a READ's or WRITE's, and the error that ends a waiting
request -- is never dropped for a full client queue: it stays in the request's
slot and is sent again on the 10 ms retry tick until the queue takes it. An
answer sent in the turn its request arrives is a single send, as every
service's is. A READ is not ended by the host closing its side: it waits for
bytes. A CLOSE answers what waits on the handle with `CLOSED` and the handle
names nothing afterwards. A client's handles are closed for it when it ends --
the driver closes every port held by the context a `WASMOS_IPC_HANGUP` names --
and the device is told PORT_OPEN(0).

Only the instance that registers `virtio-serial` serves named ports; a second
console's instance writes its kernel log and refuses every request with
`NOT_SERVING` once its registration is refused (#1274).

`examples/c/vserial_echo` is the reference client, and
`tests/test_virtio_serial_ports.py` checks the protocol against QEMU, on MSI-X
and on the INTx line of a bus with `vectors=0`: the console's guest side is
open (QEMU's `VSERPORT_CHANGE`); a named port backed by a host Unix socket
echoes what the host sends; CLOSE answers a waiting READ with `CLOSED`; an ended
client's port opens again; a port unplugged and plugged back answers
`PORT_REMOVED`, then `BAD_HANDLE`, and opens again by name; a WRITE's answer
outlasts a full client queue; two ports whose hosts do not read hold back
neither the kernel log nor each other's bytes. A bus with `max_ports=1` keeps
the kernel log and refuses OPEN with `NO_MULTIPORT`.

---

### Keyboard Driver

**Source**: `src/drivers/input/keyboard/keyboard.ts` (AssemblyScript/WASM)

Registered service name: `"kbd"` (packed as `arg0 = 0x0064626B`).

#### Hardware Interface

| Constant               | Value  | Meaning                       |
|------------------------|--------|-------------------------------|
| `KEYBOARD_STATUS_PORT` | `0x64` | PS/2 controller status        |
| `KEYBOARD_DATA_PORT`   | `0x60` | PS/2 data                     |
| `KEYBOARD_OBF_FLAG`    | `0x01` | Output buffer full            |
| `KEYBOARD_AUX_FLAG`    | `0x20` | Byte is from AUX (mouse) port |
| `KBD_IRQ`              | `1`    | PS/2 keyboard IRQ             |

`readScancode()` returns -1 if OBF is clear or if the AUX flag is set (mouse
byte; left for the mouse driver). Otherwise returns the byte from port 0x60.

#### Subscriber Model

Up to four subscriber endpoints (`MAX_SUBSCRIBERS`) are tracked in
`g_subscribers` (`-1` = empty slot). A duplicate registration is answered with
success and takes no second slot; a fifth subscriber is refused.

| Opcode  | Constant                 | Meaning                                     |
|---------|--------------------------|---------------------------------------------|
| `0x800` | `KBD_IPC_SUBSCRIBE_REQ`  | Register for key events                     |
| `0x880` | `KBD_IPC_SUBSCRIBE_RESP` | Registration reply (`arg0 = 0` OK, -1 full) |
| `0x801` | `KBD_IPC_KEY_NOTIFY`     | Key event notification                      |

`KBD_IPC_KEY_NOTIFY` fields:

| Field  | Content                                                  |
|--------|----------------------------------------------------------|
| `arg0` | `scancode` — PS/2 Set 1 scancode, 7-bit (bit 7 stripped) |
| `arg1` | `keyup` — 0 = key down, 1 = key up                       |
| `arg2` | `extended` — 1 if preceded by `0xE0` prefix, else 0      |

#### IRQ and Polling Modes

The driver is one coroutine (`initialize`) on the guest libc's `EventLoop`. It
attempts `irq_route_ipc(KBD_IRQ, g_kbd_ep)`; if that succeeds, the loop parks
until a client request or an `0xFF00` IRQ event arrives. After reading the scan
code the driver calls `irq_ack(KBD_IRQ)` — this must happen after reading the
OBF to prevent level-triggered re-fire.

If IRQ routing fails, the loop's idle hook drains the controller every
`POLL_INTERVAL_MS` (10 ms).

Extended key state (`0xE0` prefix) is tracked in `g_extended_pending` which
is reset to 0 after each complete scancode dispatch.

---

### Mouse Driver

**Source**: `src/drivers/input/mouse/mouse.ts` (AssemblyScript/WASM)

Registered service name: `"mouse"` (split across two IPC args:
`arg0 = 0x73756F6D` = `"mous"`, `arg1 = 0x65` = `'e'`).

#### Hardware Interface

| Constant           | Value  | Meaning                 |
|--------------------|--------|-------------------------|
| `CTRL_STATUS_PORT` | `0x64` | PS/2 controller status  |
| `CTRL_CMD_PORT`    | `0x64` | PS/2 controller command |
| `CTRL_DATA_PORT`   | `0x60` | PS/2 data               |
| `STATUS_OBF`       | `0x01` | Output buffer full      |
| `STATUS_IBF`       | `0x02` | Input buffer full       |
| `STATUS_AUX`       | `0x20` | AUX data present        |
| `MOUSE_IRQ`        | `12`   | PS/2 AUX IRQ            |

#### Initialization Sequence

`initMouseDevice()` runs at startup:
1. `flushOutputBuffer()` — drain any stale bytes (up to 64 reads).
2. Send `0xA8` to controller command port — enable AUX port.
3. Read CCB via `0x20` command; set bit 1 (AUX interrupt enable) via `0x60`
   write. This is required for IRQ 12 to fire.
4. Send mouse command `0xF6` (set defaults).
5. IntelliMouse handshake: set the sample rate to 200, 100, 80, then read the
   device ID with `0xF2`. ID 3 means a wheel and 4-byte packets.
6. Set the sample rate to 100 and send `0xF4` (enable streaming).

Each ACK read has a 4096-iteration timeout (`readAuxAck(4096)`).

The initialization is fail-open: a slow or virtual controller may delay ACKs.
A missing ACK is ignored and does not abort the driver.

#### Subscriber Model

Identical structure to the keyboard driver (four slots in `g_subscribers`).

| Opcode  | Constant                   | Meaning                     |
|---------|----------------------------|-----------------------------|
| `0x810` | `MOUSE_IPC_SUBSCRIBE_REQ`  | Register for move events    |
| `0x890` | `MOUSE_IPC_SUBSCRIBE_RESP` | Registration reply          |
| `0x811` | `MOUSE_IPC_MOVE_NOTIFY`    | Mouse movement/button event |

`MOUSE_IPC_MOVE_NOTIFY` fields:

| Field  | Content                                                        |
|--------|----------------------------------------------------------------|
| `arg0` | `dx` — signed 8-bit X delta                                    |
| `arg1` | `dy` — signed 8-bit Y delta (negated: PS/2 Y-axis is inverted) |
| `arg2` | `buttons` — bits [2:0]: middle, right, left                    |
| `arg3` | `wheel` — signed 8-bit notches, positive away from the user    |

#### Packet Assembly

The driver assembles PS/2 packets of `g_packet_size` bytes (3, or 4 with a
wheel) across IRQs, using `g_packet_state` and
`g_packet0`/`g_packet1`/`g_packet2` as staging bytes.

`handleAuxByte(byte)`:
- State 0: sync — byte must have bit 3 set, otherwise it is discarded.
- States 1 and 2 (and 3 for a 4-byte packet) collect the rest.
- Complete packet: if overflow bits in byte 0 [7:6] are set, drop. Otherwise
  `dx` and `dy` are 9-bit values, the movement byte with its sign bit from byte 0
  (`0x10` for X, `0x20` for Y; `ps2_packet.ts`), `dy` negated; `buttons` is byte 0
  bits [2:0]; the wheel is byte 3 negated.

A movement larger than 127 per axis is sent as several notifications. All but the
last repeat the previous buttons and carry no wheel.

`readAuxByte()` returns -1 if OBF is clear, -2 if OBF is set but AUX flag is
clear (byte belongs to keyboard driver).

---

### Compositor Input Subscription

**Source**: `src/services/gfx_compositor/gfx_compositor.zig`

The compositor subscribes to the mouse driver. It does not subscribe to the
keyboard: the vt (`src/services/vt/vt_main.c`) is the only subscriber of `kbd`,
decodes the scancodes, and forwards the keys of slot 0 to the compositor.

#### Lookup and Subscribe

Both use a name watch, so the subscription follows a restarted driver:

| Client | Watch | On binding | Sent |
|---|---|---|---|
| gfx-compositor | `g_watch_mouse` (`"mouse"`) | `on_mouse_bound` | `MOUSE_IPC_SUBSCRIBE_REQ`, answered in `on_mouse_subscribed` |
| vt | `g_watch_kbd` (`"kbd"`) | `vt_on_kbd_bound` | `KBD_IPC_SUBSCRIBE_REQ` |

When the driver ends, the client sees its hangup, forgets the endpoint, and
subscribes again at the next binding.

#### Event Handlers

`KBD_IPC_KEY_NOTIFY` is handled by the vt (`vt_handle_key_notify`). A key for
slot 0 goes to the compositor as `VT_IPC_KEY_FORWARD`, which the compositor
accepts only from the process that holds `vt` and dispatches to the focused
window.

`MOUSE_IPC_MOVE_NOTIFY` is handled by `handle_mouse_notify()`:
- Ignores a message whose sender is not the process holding `mouse`.
- Extracts `dx` and `dy` as `i8` (truncated from `arg0`/`arg1`).
- Calls `pointer_update_position(dx, dy)` — clamps pointer to screen bounds.
- If overlay is locked (gfx mode active), requests repaint of old and new
  cursor positions.
- Calls `handle_mouse_resize`, `handle_mouse_drag`, and
  `handle_mouse_press_transition` for window chrome interaction.
- Calls `maybe_emit_pointer_event` and `maybe_emit_pointer_gestures` to forward
  events to windows, and `maybe_emit_wheel` for `arg3`.
- Updates `g_pointer_buttons` from `arg2 & 0x7`.

---

### Virtual Input Injection Design

The virt-input layer — a guest service that reads host commands over the
virtio-serial transport and injects them as keyboard/mouse events — is not yet
implemented. The sections below document the intended design.

#### Host QEMU Wiring

```sh
-device virtio-serial-pci \
-chardev socket,id=virtinput,path=/tmp/wasmos-virtinput.sock,server=on,wait=off \
-device virtserialport,chardev=virtinput,name=wasmos.virtinput
```

The harness builds this shape already for any named port a test asks for
(`QemuConfig.vserial_ports`, on the kernel-log port's bus).

One named port (`wasmos.virtinput`) is reserved for this channel. Unix domain
sockets are preferred for local test orchestration.

**Test isolation requirements:**
- Use per-test socket paths to avoid collisions.
- Remove stale socket files before launch.
- Do not run UI/QEMU integration tests in parallel (shared `out/<dir>/esp`
  artifacts cause `Error deleting` races).

#### Injection IPC Contracts

A virt-input service would inject events by **sending synthetic notify
messages** in place of the keyboard and mouse drivers:

- `KBD_IPC_KEY_NOTIFY` (0x801) to the vt: inject keyboard scan codes.
- `MOUSE_IPC_MOVE_NOTIFY` (0x811) to the compositor: inject pointer deltas and
  button states.

These messages traverse the same code paths as hardware events — there is no
bypass. The compositor accepts pointer notifications only from the process that
holds the service name `mouse`, so the service has to be that provider, or the
compositor needs a way to authorize a second source. The design does not settle
which.

For keyboard injection, the virt-input service must synthesize PS/2 Set 1
scan codes (7-bit value, `extended` flag for 0xE0-prefixed codes). For mouse
injection it sends signed 8-bit deltas.

#### Text Protocol v1

Transport: UTF-8 text lines terminated by `\n`, one command per line.

Command grammar:

```
HELLO <version>
MOVE_ABS <x> <y>
MOVE_REL <dx> <dy>
BTN <left|right|middle> <down|up>
WHEEL <dy>
KEY <code> <down|up>
TEXT <utf8-text>
MOD <shift|ctrl|alt|meta> <down|up>
SYNC <token>
PING <token>
```

Response lines:

```
OK <optional-data>
ERR <code> <message>
PONG <token>
SYNCED <token>
```

Semantics:
- `HELLO` negotiates protocol version (start with `1`).
- `MOVE_ABS` converts compositor-space absolute coordinates into a delta from
  the current pointer position before emitting `MOUSE_IPC_MOVE_NOTIFY`.
- `MOVE_REL` emits the delta directly (clamp to ±127 per axis per message or
  split into multiple notifications).
- `BTN` changes one button state; emits the full button bitmask in `arg2`.
- `KEY` maps to a PS/2 Set 1 scan code + extended flag, then emits
  `KBD_IPC_KEY_NOTIFY`.
- `TEXT` synthesizes down+up scan code pairs for each character.
- `MOD` injects modifier key transitions using well-known scan codes.
- `SYNC <token>` guarantees all prior accepted commands are injected; replies
  `SYNCED <token>` once the injection queue drains.

Validation:
- Numeric parsing must reject overflow and out-of-range values.
- Unknown button/key/modifier names are hard errors (`ERR`).
- Empty lines and `#` comments are ignored.

#### Capability and Gating

The virt-input service reads host commands from the named port through the
virtio-serial protocol above. The service should be started
conditionally — either via a Kconfig feature toggle
(`WASMOS_VIRTINPUT_TESTING`, default off) or a `sysinit.rc` condition
checking for a device or configuration flag. It must not start in regular
production boots.

The virt-input service itself needs no I/O-port capability. It communicates
entirely over IPC with the virtio-serial driver and with the vt and the
compositor (via synthetic notify messages).

#### Python Test Framework Integration

`scripts/qemu_test_framework.py` adds named ports to a session:
`QemuConfig.vserial_ports` names them, each a virtserialport on the kernel-log
port's bus whose host side is a Unix socket QEMU serves, and
`QemuSession.vserial_socket(name)` is the path a test connects to.
`vserial_unplug(name)` / `vserial_replug(name)` remove the port and add it back
through QMP, and `QemuSession.monitor.poll_events()` returns QEMU's events, a
port's guest-side changes (`VSERPORT_CHANGE`, at most one per second per
device) among them.
`vserial_bus_props` adds properties to the bus device (`max_ports=1` offers no
MULTIPORT, `vectors=0` no MSI-X). Virtual
input testing would add `wasmos.virtinput` to `vserial_ports`.

Environment overrides (proposed):
- `WASMOS_QEMU_VIRTINPUT=1`
- `WASMOS_QEMU_VIRTINPUT_SOCK=/tmp/wasmos-virtinput.sock`
- `WASMOS_QEMU_VIRTINPUT_PORT=wasmos.virtinput`

A host bridge helper class would connect to the Unix socket with
timeout/retry and expose convenience methods (`move_abs`, `move_rel`, `click`,
`key_down`, `key_up`, `text`, `sync`). Tests would use `SYNC <token>` /
`SYNCED <token>` between action phases to sequence assertions against serial
log markers.

`scripts/qemu_ui_test.py` already boots to `wamos>` and optionally displays
a UI. UI automation tests would boot with `enable_virtinput`, wait for the
system ready marker, drive actions through the bridge helper, and assert
expected state transitions in serial output.

---

### Structural Invariants

1. **Port 0 is the kernel log; named ports are the only way in.** The console
   port is transmit-only and never opened by clients. Bytes from the host reach
   the guest only through a named port a client has opened, which needs a
   device that offers MULTIPORT.

2. **Injected input uses the same IPC path as hardware input.** A virt-input
   service sends `KBD_IPC_KEY_NOTIFY` to the vt and `MOUSE_IPC_MOVE_NOTIFY` to
   the compositor — the same messages the hardware drivers emit.
   There is no compositor bypass for injection.

3. **Subscriber slots are limited.** Both keyboard and mouse drivers cap
   subscribers at 4 (`MAX_SUBSCRIBERS`). The vt holds one slot of the keyboard
   driver and the compositor one of the mouse driver. A virt-input service that
   registers as a subscriber consumes one more.

4. **Mouse delta is 8-bit signed per packet.** Large absolute movements must
   be split across multiple `MOUSE_IPC_MOVE_NOTIFY` messages. `MOVE_ABS`
   commands in the text protocol must decompose the absolute-to-relative
   conversion into clamped 8-bit steps.

5. **Keyboard uses PS/2 Set 1 scan codes, not key names or Unicode.**
   The virt-input service must maintain a translation table from text-protocol
   key names to PS/2 Set 1 scan codes and extended flags. There is no
   higher-level key abstraction in the current IPC path.

6. **No parallel integration tests.** `run-qemu-test` and UI/virtinput
   integration tests share mutable `out/<dir>/esp` artifacts. Running them
   concurrently causes flaky build failures. All QEMU test targets must be
   run sequentially.
