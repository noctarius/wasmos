## Console I/O and Character Device

> **Documentation status: Implemented reference.** Everything described here is
> implemented.

This document describes the console I/O path from WASM service to terminal
output: the `wasmos_console_write` hostcall, its routing through the vt, the
chardev IPC protocol, and the read path.

**Sources**: `src/kernel/serial.c`, `src/kernel/warp/link.cpp`, `src/drivers/char/chardev/chardev_server.c`,
`abi/hostcalls.yaml`, `abi/opcodes.yaml`

---

### Overview

Every process prints through a single hostcall, `wasmos_console_write` (native
services: `api->console_write`). Where the bytes go depends on the caller's
**controlling slot** (`process_t.ctty`, set at spawn — see
`19-virtual-terminal.md`, slot model):

1. **A process with a controlling slot** — a shell and everything it starts —
   writes to that vt slot. The vt renders the slot and, while it is the
   serial-bound slot, transmits it on serial.
2. **A process without one** — drivers, services, anything started outside a
   shell — writes kernel log, which the vt shows on vt-1 and transmits while
   vt-1 is serial-bound.

A service therefore needs no knowledge of which output channel is active, and
an app's output stays on the slot it was run from.

---

### `wasmos_console_write` Hostcall

**Sources**: `src/kernel/warp/link.cpp`, `src/kernel/native_driver.c`,, `src/kernel/serial.c`

Parameters (`abi/hostcalls.yaml` `console_write`): a guest buffer and its
length. Returns 0, including for a zero length; `WASMOS_INVAL` for a negative
length; `WASMOS_ERR_KERNEL_BAD_POINTER` for a range outside linear memory.

Implementation path for a WASM caller:

1. Validates the range against the caller's linear memory.
2. Hands the range to `console_write_slot(process_current_ctty(), ...)`, which
   relays it in NUL-terminated chunks of at most one record's text
   (`VT_CONSOLE_RECORD_TEXT_MAX`, 255 bytes), each ending at the last line end
   it holds. A record reaches the ring whole or not at all, so a line of up to
   255 bytes is never cut by another writer's output or by a wait for room;
   only a longer line can be. The guarantee covers one call: a line built from
   several `console_write` calls is several writes, and another writer's output
   can land between them. Each line is therefore formatted first and written
   once — libc `printf`/`puts` and the Rust `print` batch up to 256 bytes per
   write, Zig `print` writes one formatted buffer, and the kernel's
   `klog_printf` writes one formatted line of up to 512 bytes. A line of up to
   255 bytes, newline included, written in one call is one record.
3. Each chunk is published into the vt's console ring as a record tagged with
   the slot (0 = kernel log). Before the vt registers the ring the kernel
   transmits it on COM1 itself. When the ring is too full to take it, a process
   writing to its own slot WAITS until the vt has drained room
   (`wasmos_console_ring_consumed` wakes it), so its output reaches the slot
   whole and in order; kernel log, which may not wait, is queued in the kmsg
   ring and published as the vt makes room. The vt is COM1's only writer
   (doc 19, "One writer of COM1").

A native caller's `api->console_write` (`nd_console_write`) differs: it copies
through a 128-byte kernel buffer, calls `console_write_tty` for each chunk of up
to 127 bytes, and does not wait for room. Text the ring cannot take is kept as
kernel log. It returns `WASMOS_INVAL` for a null pointer or a length of 0 or
less.

---

### `wasmos_console_read` Hostcall

Signature (`abi/hostcalls.yaml` `console_read`): `(buf: i32, len: i32) -> i32`

```
arg0 : i32 — pointer to receive buffer
arg1 : i32 — capacity of receive buffer
```

Stores at most one byte, whatever the capacity, and never blocks. Returns 1 when
a byte was stored, 0 when none is available, `WASMOS_INVAL` for a capacity of 0
or less, and `WASMOS_ERR_KERNEL_BAD_POINTER` for a bad buffer. The native
`api->console_read` drains bytes until none is available and returns the count.

Both read through `serial_read_char` (`src/kernel/serial.c`), which asks the
serial driver registered with `serial_register` over `SERIAL_DRIVER_READ_REQ`:
one call sends the request and returns 0, a later call collects the answer. It
does not read the UART itself, and without a registered driver it reports
nothing pending.

**This is not the terminal input path.** Serial and keyboard input belong to the
vt, which delivers it to a slot's reader (`VT_IPC_READ_REQ`) and to `/dev/tty`
descriptors (`19-virtual-terminal.md`, "Line Discipline"). The shipped serial
driver answers `SERIAL_DRIVER_READ_REQ` as empty so that a console read cannot
take bytes from the vt's stream, so on a running system the hostcall, and libc's
`read(STDIN_FILENO)` on top of it, return 0.

---

### Chardev IPC Protocol

**Source**: `src/drivers/char/chardev/chardev_server.c`

The chardev service is a lightweight single-byte test utility that provides
an IPC-based read/write interface. It is not the primary I/O path for
production services; it exists for integration testing where a service needs
to send or receive a single byte through an IPC-fronted pipe.

It is a normal WASM driver packed as a WASMOS-APP, loaded from initfs and
started at boot by device-manager (via a `SUBSYSTEM=="boot"` rule), exactly
like every other driver. Its `initialize` export creates a service endpoint,
self-registers under the service name `"chardev"` with the process manager,
and then serves request/reply IPC. Its clients (`examples/c/chardev_client`,
`examples/c/chardev_preempt`) await the name with `wasmos_sys_svc_await_start`
and send each request as an IPC future on a libsys event loop.

#### State

```c
static uint8_t g_last_byte;
static uint8_t g_has_data;
```

One byte of state, not a queue. A write replaces the stored byte; a read returns
the last byte written without consuming it. Until the first write
(`g_has_data == 0`) a read is answered with the `NO_DATA` status.

#### IPC Opcodes

| Opcode                        | Value | Direction        | Meaning                      |
|-------------------------------|-------|------------------|------------------------------|
| `WASM_CHARDEV_IPC_READ_REQ`   | 0x100 | client → chardev | Request the buffered byte    |
| `WASM_CHARDEV_IPC_WRITE_REQ`  | 0x101 | client → chardev | Store a byte in the buffer   |
| `WASM_CHARDEV_IPC_READ_RESP`  | 0x180 | chardev → client | Reply with the buffered byte |
| `WASM_CHARDEV_IPC_WRITE_RESP` | 0x181 | chardev → client | Acknowledge the write        |
| `WASM_CHARDEV_IPC_ERROR_RESP` | 0x1FF | chardev → client | Unsupported opcode           |

`WRITE_REQ` fields:

```
arg0 = byte value to store (low 8 bits)
```

Every reply carries a status in `arg0` and a value in `arg1`:

| Reply        | arg0 (status)                             | arg1 (value)       |
|--------------|-------------------------------------------|--------------------|
| `READ_RESP`  | 0                                         | stored byte, 0–255 |
| `READ_RESP`  | `WASMOS_ERR_CHARDEV_NO_DATA`              | 0                  |
| `WRITE_RESP` | 0                                         | byte stored        |
| `ERROR_RESP` | `WASMOS_ERR_CHARDEV_UNSUPPORTED_REQUEST`  | request opcode     |

The codes are packed `(domain, code)` values of the `chardev` domain in
`abi/errors.yaml`. A read before the first write is a `READ_RESP` with a
non-zero status, not an `ERROR_RESP`.

---

### Output Routing Summary

```
process calls printf / write
         │
         ▼
wasmos_console_write (hostcall) ──► console_write_slot(ctty)
         │
         ├── console ring registered ──► record {slot, text} ──► vt
         │     │                            ├─► slot grid ──► framebuffer (if visible)
         │     │                            └─► COM1 via serial_owner_write (if serial-bound)
         │     └── ring full ─┬─► slot writer waits for wasmos_console_ring_consumed, then publishes
         │                    └─► kernel log stays queued in the kmsg ring until the vt drains
         │
         └── no ring registered (early boot, or the vt released it) ──► COM1 directly
```

---

### Structural Invariants

1. **Serial carries the serial-bound slot.** Once the vt owns the console UART
   (COM1 on x86_64, the PL011 on aarch64), a write
   reaches the UART if and only if it belongs to the serial-bound slot (kernel
   log belongs to vt-1). The kernel transmits directly only while no console
   ring is registered -- before the vt is up, and after it released the ring --
   and for unlocked output (panic, NMI, stall diagnostics), which always goes
   straight to the UART. Kernel log a full ring cannot take waits in the kmsg
   ring, and a slot writer waits for room.
   The kernel log alone also leaves on a separate kernel-log port: by default
   a virtio console the `virtio-serial` driver feeds from the kmsg ring, or,
   with `log.serial=com2` on the kernel command line (x86_64), a second UART
   the kernel writes directly (`19-virtual-terminal.md`, kernel-log port).

2. **Chardev is a test stub, not a production I/O path.** Real services use
   the keyboard driver -- PS/2 on x86_64, virtio-input on aarch64, both
   IRQ- or MSI-driven with up to 4 subscribers -- and the
   compositor's VT for interactive I/O, not the chardev single-byte buffer.

3. **Console output is one-way.** `wasmos_console_write` pushes output into
   the vt; it does not read back from it. Reading is a separate hostcall
   (`wasmos_console_read`) with its own input source.

4. **Serial output is polled, not dropped.** The transmit path spins on the
   UART's transmit-ready bit before every byte (`com1_serial_put_char`), so a
   write costs time proportional to its length at 115200 baud. There is no
   transmit queue and no timeout. Slot output gets backpressure from the console
   ring; kernel log can be lost to the vt only when the 64 KiB kmsg ring
   overwrites it before the vt drained it, and the kernel publishes
   `[kernel log: N bytes not shown]` in its place.
