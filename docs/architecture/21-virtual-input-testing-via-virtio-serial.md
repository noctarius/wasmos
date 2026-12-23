## Virtual Input Testing via Virtio-Serial

> **Documentation status: Mixed reference and proposal.** The driver,
> keyboard, mouse, and input subscription sections describe the source.
> "Virtual Input Injection Design" is a proposal: no host-to-guest input channel
> over virtio-serial exists.

This document describes what the virtio-serial driver is today, the keyboard and
mouse driver IPC contracts, the compositor's and vt's input subscription model, and the
design for the not-yet-implemented virtual input injection layer that would sit
on top of those contracts.

---

### What Is Implemented

| Component                                        | State           | Source                                           |
|--------------------------------------------------|-----------------|--------------------------------------------------|
| Virtio-serial kernel-log port (port 0 transmit)  | Implemented     | `src/drivers/char/virtio_serial/virtio_serial.c`      |
| Device manager match rule for virtio-serial      | Implemented     | `scripts/system/devmgr/rules/default.<arch>.rules`      |
| PS/2 keyboard driver (IRQ-driven + polling)      | Implemented     | `src/drivers/input/keyboard/keyboard.ts`               |
| PS/2 mouse driver (IRQ-driven + polling)         | Implemented     | `src/drivers/input/mouse/mouse.ts`                     |
| virtio-input keyboard + mouse driver (aarch64)   | Implemented     | `src/drivers/input/virtio_input/virtio_input.c`        |
| Compositor mouse subscription                    | Implemented     | `src/services/gfx_compositor/gfx_compositor.zig` |
| vt keyboard subscription                         | Implemented     | `src/services/vt/vt_main.c`                      |
| Python QEMU test framework                       | Implemented     | `scripts/qemu_test_framework.py`                 |
| Virtio-serial MULTIPORT, receive path, protocol  | **Not started** | —                                                |
| Virt-input service (protocol parser + injection) | **Not started** | —                                                |

---

### Virtio-Serial Driver

**Source**: `src/drivers/char/virtio_serial/virtio_serial.c`

The driver is the system's kernel-log port, not an input channel. It drives a
virtio console (`1AF4:1003` transitional, `1AF4:1043` modern) over the virtio
1.x transport, through its BAR 4 window, and uses port 0's transmit queue
only: it follows the kmsg ring and writes the kernel log to the host
([Virtual Terminal](19-virtual-terminal.md), kernel-log port). It accepts no
features beyond VERSION_1, so the device has one port and no control queues,
it reads nothing from the host, and it serves no IPC requests.

The virt-input channel below needs what that driver deliberately does not
negotiate: VIRTIO_CONSOLE_F_MULTIPORT, for the named `wasmos.virtinput` port and
the control queues that announce it, a receive queue, and a service protocol in
the reserved `virtio_serial` opcode range (`abi/opcodes.yaml`, which still
lists the retired register-access requests). The kernel-log port would stay
port 0.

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

The virt-input service requires the virtio-serial data plane to be
implemented before it can read host commands. The service should be started
conditionally — either via a Kconfig feature toggle
(`WASMOS_VIRTINPUT_TESTING`, default off) or a `sysinit.rc` condition
checking for a device or configuration flag. It must not start in regular
production boots.

The virt-input service itself needs no I/O-port capability. It communicates
entirely over IPC with the virtio-serial driver (once the data plane exists)
and with the vt and the compositor (via synthetic notify messages).

#### Python Test Framework Integration

The existing `scripts/qemu_test_framework.py` provides `QemuConfig` and
`QemuSession` but has no virtinput fields. To enable virtual input testing,
`QemuConfig` would need:

```python
virtinput_socket_path: str = ""
virtinput_port_name: str = "wasmos.virtinput"
enable_virtinput: bool = False
```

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

1. **Virtio-serial carries the kernel log out, and nothing in.** It transmits
   on port 0 only and negotiates no MULTIPORT. Any component that depends on
   reading bytes from the host over virtio-serial (including the virt-input
   service) needs the multiport receive path described above first.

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
