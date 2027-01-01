## Drivers and Services

> **Documentation status: Mixed reference and proposal.** The drivers,
> services, supervisor, rule system, startup chain, and orderly shutdown describe
> the source. Device removal and the items marked not built or not yet
> implemented are future work ([Device Lifecycle](43-device-lifecycle.md)).

This document describes each implemented driver and service: its role, the IPC
endpoints it exposes, the capabilities it requires, and the component-level
interactions that make up the boot chain. The authoritative opcode table for
all IPC message types is `abi/opcodes.yaml`. Each component's `linker.metadata` is
authoritative for its capabilities and resources.

---

### IPC Opcode Allocation

The table is `abi/opcodes.yaml`; the C enums in `wasmos_driver_abi.h` and the
constants of the other guest languages are generated from it. Every subsystem
has a range, and a value has a meaning only on the endpoint it is sent to:
`gfx` and `proc_manager` both start at `0x200`, and `netdrv` and `font` share
`0xA00–0xAFF`.

| Range         | Subsystem                                          |
|---------------|----------------------------------------------------|
| `0x100–0x1FF` | chardev                                            |
| `0x200–0x2FF` | process-manager (spawn, wait, kill, brokers, registry, DMA) |
| `0x200–0x2FF` | gfx-compositor                                     |
| `0x300–0x3FF` | block device                                       |
| `0x400–0x4FF` | filesystem; fs-manager from `0x420` and `0x4A0`    |
| `0x500–0x5FF` | serial                                             |
| `0x600–0x6FF` | framebuffer text (fbtext)                          |
| `0x700–0x7FF` | virtual terminal (VT)                              |
| `0x800–0x8FF` | input (keyboard, mouse, RTC, virtio-serial)        |
| `0x900–0x9FF` | device-manager                                     |
| `0xA00–0xAFF` | netdrv (network interface drivers)                 |
| `0xA00–0xAFF` | font                                               |
| `0xB00–0xBFF` | net-stack                                          |
| `0xC00–0xCFF` | hrng (hardware entropy)                            |
| `0xD00–0xDFF` | pci-bus                                            |
| `0xE00–0xEFF` | volume                                             |
| `0xF00–0xFFF` | partition                                          |
| `0x1000–0x10FF` | supervisor                                       |
| `0x1100–0x11FF` | display presenter                                |
| `0x1200–0x12FF` | keyring                                          |
| `0x1300–0x13FF` | audio service ([Audio](39-audio.md))             |
| `0x1400–0x14FF` | pcm sound drivers ([Audio](39-audio.md))         |
| `0x1500–0x15FF` | midi service ([Audio](39-audio.md))              |
| `0x1600–0x16FF` | filechooser                                      |
| `0x1700–0x17FF` | workbench                                        |
| `0x1800–0x18FF` | appreg                                           |
| `0x1900–0x19FF` | sysfs                                            |
| `0xFF00–0xFFFF` | system (kernel events, health, shutdown; valid on any endpoint) |

---

### Implemented Drivers

Every driver that routes an interrupt line owes an `irq_ack` for every IRQ
event delivered to it, whether or not its own device raised it. The kernel
masks a line on dispatch and reopens it only when every sharer has acked
([x86 CPU Architecture](05-x86-cpu-architecture.md), "IRQ Line Table"), so a
driver that acks only when it finds work of its own, or only inside the wait
for one request's completion, holds its sharers' interrupts masked until the
ack deadline. Such a driver receives its IRQ events on a dedicated endpoint,
so a wait for a completion never consumes a client's request, and acks on
each pass of its main loop that took an event. A driver that services no
interrupt keeps its device from raising one: a virtio driver polling a queue
sets `VRING_AVAIL_F_NO_INTERRUPT` on it after every layout
(`vring_disable_interrupts`, `wasmos/vring.h`) and reads the ISR on its poll to
de-assert a line the device raised anyway, since an unacknowledged
level-triggered interrupt on a shared line re-fires for the driver that routed
it.

#### `ata` — ATA Block Driver

- **Kind:** WASM driver; `FLAG_DRIVER|FLAG_STORAGE_BOOTSTRAP`
- **PCI match:** class `0x01`, subclass `0x01`, any vendor/device
- **Capabilities:** `io.port` (0x01F0–0x03F7, 0x0170–0x0376, and BAR 4),
  `irq.route`, `dma.buffer` (16 pages), `svc.class`, `inventory.storage`
- **Registers:** service `ata`; class `block`, one instance per drive
- **Entry bindings:** `proc.endpoint`
- **Resources:** 16 stack pages, 16 heap pages

Supports ATA IDENTIFY, sector read and write, and cache flush. Publishes block-device records to
device-manager via `DEVMGR_PUBLISH_BLOCK_DEVICE` once a device is confirmed
present. The `storage_bootstrap=true` flag pins this driver to the initfs rule
set.

**PIO completion is interrupt-driven.** IDENTIFY runs polled
during probe; the driver then routes IRQ 14 (the primary channel's fixed ISA
line — the PIIX IDE function exposes no PCI interrupt pin, so it is not
discoverable from the device record) and clears `nIEN` in Device Control
(`0x3F6`) so the drive may assert INTRQ at all. Sector waits then block on a
dedicated interrupt endpoint instead of spinning on the status register.

Two properties keep this from becoming a boot-path dependency:

- Every wait reads status **before** sleeping, so a condition that is already
  true (a pre-command idle check, which has no interrupt coming) never waits.
- If the line is routed but no interrupt ever arrives, the driver abandons the
  interrupt after a bounded number of empty sleeps, quiets the drive, drops the
  route, and reverts to polling for the rest of the boot. Failure to route or to
  clear `nIEN` is likewise non-fatal — the driver behaves exactly as it did
  before.

Servicing an interrupt owes two things and both matter: reading the status
register de-asserts INTRQ at the drive, and `irq_ack` reopens the line the
kernel masked on dispatch. An event that arrives and is never acked leaves the
line masked permanently.

**Reads are bus-master DMA once bus mastering is on.** The driver programs the
bus-master IDE engine (BMIDE, a PRD table in its own block buffer) into the
client's borrowed transfer buffer, and falls back to PIO for anything it cannot
map. It never assumes bus mastering: when a previous driver of the
function ended, the kernel cleared Bus Master Enable ([Capability and
Policy](10-capability-and-policy.md), "Device Quiesce"), and a bus-master
transfer programmed then completes at the drive without moving a byte. So on
every start the driver stops both engines and asks pci-bus for bus mastering
(`PCI_IPC_BUS_MASTER_REQ`, its function from the `pci=` startup argument),
without waiting; it serves PIO until pci-bus answers. The driver reports its
transfer mode once at startup rather than logging a per-request "fallback",
which used to read like an intermittent failure.

**ata is a supervised unit** (`ata@pci:<bb>:<dd>.<f>`, `restart=on-failure`
on its initfs rule) and is respawned from the initfs, which it does not serve.
The partition manager follows it for `/boot` and `/user`, and fs-wfs for
`/wfs` on its whole disk; a transfer in flight is held and resent to the
successor (`tests/test_ata_restart.py`).

Block IPC opcodes:

| Opcode                    | Value   | Meaning           |
|---------------------------|---------|-------------------|
| `BLOCK_IPC_READ_REQ`      | `0x300` | Read sectors      |
| `BLOCK_IPC_WRITE_REQ`     | `0x301` | Write sectors     |
| `BLOCK_IPC_IDENTIFY_REQ`  | `0x302` | Identify device   |
| `BLOCK_IPC_FLUSH_REQ`     | `0x304` | Flush write cache |
| `BLOCK_IPC_READ_RESP`     | `0x380` | Read response     |
| `BLOCK_IPC_WRITE_RESP`    | `0x381` | Write response    |
| `BLOCK_IPC_IDENTIFY_RESP` | `0x382` | Identify response |
| `BLOCK_IPC_FLUSH_RESP`    | `0x383` | Flush response    |
| `BLOCK_IPC_ERROR`         | `0x3FF` | Error response    |

READ and WRITE name a `wasmos_block_request_t` in a buffer the client owns; it
carries the target device, the sector range, and the data location.

#### `fs-fat` — FAT12/16/32 Filesystem Driver

- **Kind:** WASM driver
- **Capabilities:** `ipc.basic`, `svc.class`
- **Requires:** an instance of the class `block`
- **Entry bindings:** `proc.endpoint`
- **Resources:** 16 stack pages, 16 heap pages

Supports FAT12/16/32, read and write, on any `block` instance: the `id=` startup
argument names the device and `mount=` the mount point. Serves listing, open,
read, write, stat, seek, close, unlink, rename, mkdir and rmdir, and follows
cluster chains across clusters.

`fs-fat` registers one endpoint under a service name derived from its mount and
as an instance of the class `fs.backend`, with `WASMOS_SVC_FLAG_WANTS_SHUTDOWN`.
fs-manager finds it through the class and reads its mount, filesystem type, and
device with `FSMGR_IPC_BACKEND_INFO_REQ`; clients reach it only through `fs.vfs`.

Filesystem IPC opcodes:

| Opcode                 | Value   | Meaning                     |
|------------------------|---------|-----------------------------|
| `FS_IPC_OPEN_REQ`      | `0x400` | Open file                   |
| `FS_IPC_READ_REQ`      | `0x401` | Read bytes                  |
| `FS_IPC_CLOSE_REQ`     | `0x402` | Close file                  |
| `FS_IPC_STAT_REQ`      | `0x403` | Stat file                   |
| `FS_IPC_READY_REQ`     | `0x404` | Check readiness             |
| `FS_IPC_SEEK_REQ`      | `0x405` | Seek                        |
| `FS_IPC_WRITE_REQ`     | `0x406` | Write bytes                 |
| `FS_IPC_UNLINK_REQ`    | `0x407` | Delete file                 |
| `FS_IPC_MKDIR_REQ`     | `0x408` | Create directory            |
| `FS_IPC_RMDIR_REQ`     | `0x409` | Remove directory            |
| `FS_IPC_READDIR_REQ`   | `0x410` | Read directory entries      |
| `FS_IPC_CHDIR_REQ`     | `0x412` | Change directory            |
| `FS_IPC_READ_APP_REQ`  | `0x413` | Declared; not sent or served |
| `FS_IPC_READ_PATH_REQ` | `0x414` | Read file by path           |
| `FS_IPC_RENAME_REQ`    | `0x415` | Rename                      |
| `FS_IPC_SYMLINK_REQ`   | `0x416` | Create symbolic link        |
| `FS_IPC_READLINK_REQ`  | `0x417` | Read symbolic link target   |
| `FS_IPC_RESP`          | `0x480` | Success response            |
| `FS_IPC_SYMLINK_REDIRECT` | `0x482` | Backend to fs-manager: the path met a link |
| `FS_IPC_ERROR`         | `0x4FF` | Error response              |

fs-manager serves CHDIR and READ_PATH itself and routes the rest. FAT has no
symbolic links.

#### `fs-init` — Initfs Filesystem Driver

- **Kind:** WASM driver
- **Capabilities:** `ipc.basic`, `svc.class`
- **Registers:** service `initfs.rules`, class `fs.backend`
- **Entry bindings:** `proc.endpoint`

Exposes the initfs image (loaded into RAM at boot) as a read-only filesystem
at `/init`. Used by device-manager to load the bootstrap rule file before the FAT
partition is online.

#### `chardev` — Character Device Test Server

- **Kind:** WASM driver, package `chardev-server`
- **Capabilities:** `ipc.basic`
- **Registers:** `chardev`
- **Entry bindings:** `proc.endpoint`

An IPC loopback device used by the `chardevc` example. It holds one byte: a
write stores it, and a read returns the last byte written or fails with
`WASMOS_ERR_CHARDEV_NO_DATA`. It has no connection to the console.

Chardev IPC opcodes:

| Opcode                        | Value   | Meaning          |
|-------------------------------|---------|------------------|
| `WASM_CHARDEV_IPC_READ_REQ`   | `0x100` | Read the byte    |
| `WASM_CHARDEV_IPC_WRITE_REQ`  | `0x101` | Write the byte   |
| `WASM_CHARDEV_IPC_READ_RESP`  | `0x180` | Read response    |
| `WASM_CHARDEV_IPC_WRITE_RESP` | `0x181` | Write response   |
| `WASM_CHARDEV_IPC_ERROR_RESP` | `0x1FF` | Error response   |

#### `framebuffer` — EFI/VESA Framebuffer Driver (Native)

- **Kind:** native ELF driver; `FLAG_DRIVER|FLAG_NATIVE`, built for the
  ring-3 loader, as the PCI and ramfb variants are
- **Capabilities:** `mmio.map` (the framebuffer geometry, the
  `BUFFER_KIND_FRAMEBUFFER` object and the framebuffer controller role, #762)
- **Registers:** `fb`, as the PCI and ramfb variants do

Reads the framebuffer the bootloader recorded with the `framebuffer_info`
system call, validates its geometry, and maps it by acquiring the
`BUFFER_KIND_FRAMEBUFFER` transfer-buffer object (`xfer_buffer_acquire`), which
returns a user mapping of the whole framebuffer; it then registers as the
framebuffer controller (`console_register_fb`). Serves the fbtext IPC protocol for whole-grid
blits of 16-byte cells (doc 20, "Cell Rendering"), cursor, scrolling, clearing,
and mode queries.

Framebuffer text IPC opcodes:

| Opcode                          | Value   | Meaning                           |
|---------------------------------|---------|-----------------------------------|
| `FBTEXT_IPC_CELL_WRITE_REQ`     | `0x600` | Retired; value reserved           |
| `FBTEXT_IPC_CURSOR_SET_REQ`     | `0x601` | Set cursor position               |
| `FBTEXT_IPC_SCROLL_REQ`         | `0x602` | Scroll region                     |
| `FBTEXT_IPC_CLEAR_REQ`          | `0x603` | Clear screen                      |
| `FBTEXT_IPC_CONSOLE_MODE_REQ`   | `0x604` | Retired; nothing sends it         |
| `FBTEXT_IPC_GEOMETRY_REQ`       | `0x605` | Query cols/rows                   |
| `FBTEXT_IPC_GFX_OVERLAY_REQ`    | `0x606` | Lock/unlock for compositor        |
| `FBTEXT_IPC_QUERY_CAPS_REQ`     | `0x607` | Query capability bitmask          |
| `FBTEXT_IPC_QUERY_MODES_REQ`    | `0x608` | Query available video modes       |
| `FBTEXT_IPC_SET_RESOLUTION_REQ` | `0x609` | Request resolution change         |
| `FBTEXT_IPC_BLIT_ATTACH_REQ`    | `0x60A` | Lend the cell-grid buffer         |
| `FBTEXT_IPC_BLIT_GRID_REQ`      | `0x60B` | Render the whole grid             |
| `FBTEXT_IPC_GEOMETRY_CHANGED`   | `0x60C` | Notify: text grid changed (to vt) |
| `FBTEXT_IPC_PRESENTER_REQ`      | `0x60D` | Display presenter asks for flushes |
| `FBTEXT_IPC_RESP`               | `0x680` | Success response                  |
| `FBTEXT_IPC_ERROR`              | `0x6FF` | Error response                    |

Capability flags: `FBTEXT_CAP_SET_RESOLUTION = 1<<0`, `FBTEXT_CAP_QUERY_MODES = 1<<1`.

#### `framebuffer_pci` — PCI VGA Framebuffer Driver (Native)

Package `fbpci`, source `src/drivers/gpu/bochs`.

- **Kind:** native ELF driver; `FLAG_DRIVER|FLAG_NATIVE`
- **PCI match:** class `0x03`, subclass `0x00`, prog_if `0x00`
- **Capabilities:** `io.port` (region 0: the Bochs VBE index/data ports
  `0x01CE`-`0x01D0`; the 16-bit data register at `0x01CF` spans `0x01D0`),
  `mmio.map` (the framebuffer, as `framebuffer`)

PCI VGA variant of the framebuffer driver. Spawned by the boot-FAT rule when a
matching PCI graphics device is discovered. Changes the mode through the Bochs
VBE (DISPI) registers, written with `io_region_write` at offsets 0 (index) and
1 (data) of region 0, never with raw port I/O; a refused register write fails
the `SET_RESOLUTION`.

#### `framebuffer_ramfb` — QEMU ramfb Framebuffer Driver (Native, aarch64)

Package `fbramfb`, source `src/drivers/gpu/ramfb`.

- **Kind:** native ELF driver; `FLAG_DRIVER|FLAG_NATIVE`
- **ACPI match:** `_HID` `QEMU0002` (the fw_cfg device; `default.aarch64.rules`)
- **Capabilities:** `mmio.map` (region 0: the fw_cfg register window), `dma.buffer`
  (one page)

ramfb variant of the framebuffer driver. QEMU's ramfb scans out of guest RAM the
firmware allocated and reported as the GOP framebuffer; the driver serves it
with the shared FBTEXT server and changes the mode by rewriting the fw_cfg file
`etc/ramfb` (address, XRGB8888, width, height, stride) with the same buffer.
QEMU accepts fw_cfg file writes only through the DMA interface, so the driver
locates `etc/ramfb` in the fw_cfg file directory and writes it through a DMA
descriptor in its one DMA page. The harness and `run-qemu*` targets attach
`-device ramfb` on aarch64 (`ARCHES` in `scripts/buildgen/toolchains.py`).

#### `keyboard` — PS/2 Keyboard Driver

- **Kind:** WASM driver
- **ACPI match:** class `0x09`, subclass `0x00` (PNP0303 — AT keyboard/i8042)
- **Capabilities:** `io.port`, `irq.route`
- **Entry bindings:** `proc.endpoint`

Services subscriber registration and delivers key events.

| Opcode                   | Value   | Meaning                 |
|--------------------------|---------|-------------------------|
| `KBD_IPC_SUBSCRIBE_REQ`  | `0x800` | Register for key events |
| `KBD_IPC_SUBSCRIBE_RESP` | `0x880` | Subscription confirmed  |
| `KBD_IPC_KEY_NOTIFY`     | `0x801` | Key event notification  |

#### `mouse` — PS/2 Mouse Driver

- **Kind:** WASM driver
- **ACPI match:** class `0x09`, subclass `0x02` (PNP0F03/PNP0F13 — PS/2 mouse)
- **Capabilities:** `io.port`, `irq.route`
- **Entry bindings:** `proc.endpoint`

| Opcode                     | Value   | Meaning                                            |
|----------------------------|---------|----------------------------------------------------|
| `MOUSE_IPC_SUBSCRIBE_REQ`  | `0x810` | Register for move events                           |
| `MOUSE_IPC_SUBSCRIBE_RESP` | `0x890` | Subscription confirmed                             |
| `MOUSE_IPC_MOVE_NOTIFY`    | `0x811` | Move/button event (arg0=dx, arg1=dy, arg2=buttons, arg3=wheel) |

#### `virtio_gpu` — virtio-gpu Display Presenter

- **Kind:** WASM driver
- **PCI match:** vendor `0x1AF4`, device `0x1050` (modern virtio-gpu),
  supervised; the same function also spawns the generic native `framebuffer`
  driver, which serves the text console on the scanout
- **Capabilities:** `mmio.map`, `dma.buffer`, `irq.route`; region 0 is BAR 4
- **Entry bindings:** `proc.endpoint`
- **Registers:** `display`

Presents the kernel's framebuffer -- the scanout the boot loader allocated for
a blit-only GOP -- on scanout 0 of the device, and serves
`DISPLAY_IPC_FLUSH_REQ` from the compositor and the FBTEXT server
([20-graphics-framebuffer-and-compositor.md](20-graphics-framebuffer-and-compositor.md),
"Display Presenter"). Only the control queue is driven (MSI-X, else INTx, else
polled on the loop tick); 3D and runtime mode setting are not.

#### `virtio_input` — virtio-input Keyboard and Mouse Driver (aarch64)

- **Kind:** WASM driver
- **PCI match:** vendor `0x1AF4`, device `0x1052` (modern virtio-input); one
  instance per function, supervised (`ENV{RESTART}="on-failure"`)
- **Capabilities:** `mmio.map`, `dma.buffer`, `irq.route`; region 0 is BAR 4
- **Entry bindings:** `proc.endpoint`

Stands in for the PS/2 pair on a machine without an i8042. Each instance reads
the device's `EV_BITS` configuration and takes one role: a device with relative
axes is a mouse and registers `mouse`; one with keys and no axes is a keyboard
and registers `kbd`. Each role speaks the PS/2 driver's protocol above, so
clients cannot tell the two apart: key events become `KBD_IPC_KEY_NOTIFY` with
the PS/2 Set 1 scancode of the evdev key code (extended keys flagged), and the
motion and buttons between two `SYN_REPORT`s become `MOUSE_IPC_MOVE_NOTIFY`s
of at most 127 per axis. A device with only absolute axes
(`virtio-multitouch-pci`) is declined: the driver resets it and exits 0 (doc 16,
rule 7). QEMU's `virtio-tablet-pci` reports a relative wheel as well and is taken
for a mouse whose absolute motion is ignored (#376, #580). Only the eventq is configured; the statusq (LEDs) is left off.

#### `uart16550` and `pl011` — UART Serial Drivers

- **Kind:** WASM drivers (AssemblyScript), one per chip over the shared core
  `src/drivers/tty/serial/serial_core.ts`
- **`uart16550` (x86_64):** ACPI match class `0x07`, subclass `0x00` (PNP0501);
  capabilities `io.port`, `irq.route`
- **`pl011` (aarch64):** ACPI match `ATTR{hid}=="ARMH0011"`; capabilities
  `mmio.map`, `irq.route`
- **Registers:** the console instance registers `sin`; any other a name derived
  from its base (`s2f8`)

One instance serves one UART. Received bytes are drained from the FIFO in the
interrupt handler and forwarded to the subscribed vt as
`VT_IPC_SERIAL_INPUT_REQ`.

| Opcode                      | Value   | Meaning                       |
|-----------------------------|---------|-------------------------------|
| `SERIAL_DRIVER_WRITE_REQ`   | `0x500` | Write bytes                   |
| `SERIAL_DRIVER_READ_REQ`    | `0x501` | Read bytes                    |
| `SERIAL_IPC_SUBSCRIBE_REQ`  | `0x502` | Subscribe to received bytes   |
| `SERIAL_DRIVER_RESP`        | `0x580` | Success response              |
| `SERIAL_IPC_SUBSCRIBE_RESP` | `0x582` | Subscription confirmed        |
| `SERIAL_DRIVER_ERROR`       | `0x5FF` | Error response                |

#### `rtc`, `pl031` and `rtc_efi` — Real-Time Clock Drivers

- **Kind:** WASM drivers (AssemblyScript), one per clock, all registering the
  service name `rtc`
- **`rtc` (x86_64):** the CMOS MC146818. ACPI match class `0x08`, subclass
  `0x03` (PNP0B00); capabilities `io.port`, `irq.route`
- **`pl031` (aarch64, `WASMOS_RTC_PL031`):** the Arm PL031. ACPI match
  `ATTR{hid}=="PL031"`, a device acpi-bus publishes from its board table: QEMU
  virt's DSDT does not describe its PL031 (0x09010000), so acpi-bus adds it
  when the tables' OEM ID is QEMU's and a GTDT is present. Capability
  `mmio.map`
- **`rtc_efi` (aarch64, `WASMOS_RTC_EFI`):** the firmware clock, UEFI GetTime
  and SetTime run by the kernel (`src/kernel/efi_rtc.c`) for the
  `rtc_efi_get`/`rtc_efi_set` host calls. Started by a boot rule
  (`SUBSYSTEM=="boot"`), so it is not a supervised unit. Capability `rtc.efi`.
  The loader hands the runtime services over only in this configuration
  ([Boot and Handoff](04-boot-and-handoff.md)); without them the driver does
  not register
- **Entry bindings:** `proc.endpoint`

The drivers share `src/drivers/rtc/core/rtc_core.ts` (registration and the request
loop) and `rtc_time.ts` (the six-field UTC time, its wire packing, validation
-- the day is checked against its month -- and epoch-seconds conversion); a
backend supplies `init`, `read` and `set`. The PL031 holds seconds since
1970-01-01 UTC. The protocol carries years 1970-2099; the core answers a read
outside them, from any backend, with `rtc.OUT_OF_RANGE`, and a `set` still
repairs such a clock. The Kconfig choice "Real-time clock
(aarch64)" decides which aarch64 driver a build ships a rule for
(`RTC_RULES`, `scripts/system/BUILD.py`).

| Opcode              | Value   | Meaning           |
|---------------------|---------|-------------------|
| `RTC_IPC_READ_REQ`  | `0x820` | Read current time |
| `RTC_IPC_SET_REQ`   | `0x821` | Set time          |
| `RTC_IPC_READ_RESP` | `0x8A0` | Read response     |
| `RTC_IPC_SET_RESP`  | `0x8A1` | Set response      |
| `RTC_IPC_ERROR`     | `0x8FF` | Error response    |

#### `virtio-serial` — VirtIO Console Driver (kernel-log port, named ports)

- **Kind:** WASM driver
- **PCI match:** vendor `0x1AF4`, device `0x1003` (transitional) or `0x1043`
  (modern)
- **Capabilities:** `mmio.map`, `dma.buffer`, `irq.route`
- **Regions:** region 0 = BAR 4 (`kind = "bar"`), a memory-mapped window
- **Registers:** service `virtio-serial` (the named-port protocol,
  `VIRTIO_SERIAL_IPC_*`)
- **Entry bindings:** `proc.endpoint`

The kernel-log port ([Virtual Terminal](19-virtual-terminal.md)) and the
guest's way to the console's named ports. The driver brings a virtio console up
over the virtio 1.x transport, negotiating `VIRTIO_CONSOLE_F_MULTIPORT` when
offered, subscribes to the kmsg ring (`kmsg_subscribe`), replays it from the
oldest retained byte and then writes every new record to port 0, using the
logger's ring follower (`logger_stage.c`, tagged `[virtio-serial]`) so bytes the
ring overwrote first are reported in place. With MULTIPORT it runs the control
protocol and serves OPEN / READ / WRITE / CLOSE of named ports through request
descriptors in client-owned transfer buffers, with deferred READ and WRITE
replies, on an MSI-X vector or a routed INTx line
([Virtual Input Testing via Virtio-Serial](21-virtual-input-testing-via-virtio-serial.md),
"Virtio-Serial Driver"). It is not supervised: a restart would replay the whole
retained ring onto a port that already carries it.

#### `virtio-rng` — VirtIO Hardware Entropy Driver

- **Kind:** WASM driver
- **PCI match:** vendor `0x1AF4`, device `0x1005` (transitional) or `0x1044`
  (modern)
- **Capabilities:** `mmio.map`, `irq.route`, `dma.buffer`, `svc.class`
- **Regions:** region 0 = BAR 4 (`kind = "bar"`), a memory-mapped window
- **Registers:** concrete service `virtio-rng`, class `hrng`, instance `0`
- **Entry bindings:** `proc.endpoint`

The driver speaks the virtio 1.x PCI transport (`wasmos/virtio_modern.h`): it
finds its common-config, notify and ISR structures in its own function's
capability list (`virtio_pci_caps.h`, read through `pci_config_read`, which a
driver may use for the function its spawn profile names) and reaches them
through its BAR 4 window with the `io_region_*` host calls. A device that
places them in another BAR is refused. It touches no I/O port.

The driver owns one request virtqueue and a 4096-byte DMA pool. A client grants
the driver write access to a transfer buffer and sends `HRNG_IPC_GET_BYTES_REQ`.
The driver completes the virtqueue request, copies produced entropy into that
buffer, and replies asynchronously.

| Opcode                   | Value   | Meaning                                      |
|--------------------------|---------|----------------------------------------------|
| `HRNG_IPC_GET_BYTES_REQ` | `0xC00` | `arg0=buffer_id`, `arg1=requested byte count` |
| `HRNG_IPC_RESP`          | `0xC80` | `arg0=bytes written`                         |
| `HRNG_IPC_ERROR`         | `0xCFF` | `arg0=HRNG_STATUS_*`                         |

`HRNG_MAX_BYTES_PER_REQ` is 4096. `libsys` splits larger byte-array requests
through its event-loop intent mechanism. sysfs serves `/dev/urandom` from this
class, one request per READ ([sysfs](40-sysfs.md), "Node Kinds").

#### `virtio_snd` — virtio Sound Driver

- **Kind:** WASM driver (Zig), entry `async_initialize`
- **PCI match:** vendor `0x1AF4`, device `0x1059`; supervised, restart on failure
- **Capabilities:** `mmio.map` (BAR 4), `irq.route`, `dma.buffer` (40 pages), `svc.class`
- **Registers:** class `pcm`

Plays one output stream in the canonical format (S16LE stereo 48 kHz) for one
client, the audio service. The `pcm` protocol, the ring it consumes and the
period clock are described in [Audio](39-audio.md).

#### `ac97` — Intel AC'97 Sound Driver

- **Kind:** WASM driver (Zig), entry `async_initialize`; x86_64 only
- **PCI match:** vendor `0x8086`, device `0x2415`; supervised, restart on failure
- **Capabilities:** `io.port` (BAR 0 mixer, BAR 1 bus master), `irq.route` (INTx), `dma.buffer` (34 pages), `svc.class`
- **Registers:** class `pcm`

The same `pcm` service as `virtio_snd`; both serve it through
`src/drivers/sound/pcm_server.zig`.

#### Other Drivers

These have documents of their own.

| Driver | Role | Capabilities | Registers |
|---|---|---|---|
| `virtio-blk` (Zig) | virtio block device, PCI `0x1AF4`:`0x1001`/`0x1042`; the same block protocol as `ata` | `mmio.map` (BAR 4), `irq.route`, `dma.buffer` (16 pages), `svc.class`, `inventory.storage` | class `block` |
| `partition-manager` (Zig) | publishes each partition of a disk as a block device ([Partition Manager](36-partition-manager-and-block-identity.md)) | `ipc.basic`, `svc.class`, `inventory.storage` | `partition`, class `block` |
| `virtio-net` | virtio network device, PCI class `0x02`/`0x00`, vendor `0x1AF4` ([Networking](22-networking-virtio-net-and-stack.md)) | `mmio.map` (BAR 4), `irq.route`, `dma.buffer` (80 pages), `svc.class` | `virtio.net`, class `net.ifc` |
| `fs-wfs` | the WFS filesystem ([Filesystem Stack](18-filesystem-stack.md)) | `ipc.basic`, `svc.class` | class `fs.backend` |
| `fs-tmpfs` (Zig) | in-memory filesystem, one instance per mount ([Filesystem Stack](18-filesystem-stack.md)) | `ipc.basic`, `svc.class` | class `fs.backend` |
| `fs-sysfs` (Zig) | `/sys` ([sysfs](40-sysfs.md)) | `ipc.basic`, `svc.class` | classes `fs.backend`, `sysfs` |

---

### Implemented Services

#### `process-manager` — Process and Service Registry

Kernel-hosted service that owns process lifecycle, service registry, and DMA
buffer coordination. It is not a WASMOS-APP but runs in the same IPC space.

Process-manager IPC opcodes (selected):

| Opcode                          | Value   | Meaning                                  |
|---------------------------------|---------|------------------------------------------|
| `PROC_IPC_SPAWN`                | `0x200` | Spawn by module index (async)            |
| `PROC_IPC_WAIT`                 | `0x201` | Wait for process exit                    |
| `PROC_IPC_KILL`                 | `0x202` | Kill process                             |
| `PROC_IPC_STATUS`               | `0x203` | Query process status                     |
| `PROC_IPC_SPAWN_NAME`           | `0x204` | Spawn by name                            |
| `0x205`                         | retired | was SPAWN_CAPS (grant in argument words) |
| `PROC_IPC_MODULE_META_PATH`     | `0x207` | Query module metadata by path            |
| `PROC_IPC_SPAWN_CAPS_V2`        | `0x208` | Spawn with a capability descriptor       |
| `PROC_IPC_SPAWN_PATH`           | `0x209` | Spawn from explicit file path            |
| `0x20A`                         | retired | was SPAWN_PATH_CAPS                      |
| `PROC_IPC_SPAWN_SYNC`           | `0x20B` | Spawn by index, block until NOTIFY_READY |
| `PROC_IPC_NOTIFY_READY`         | `0x20C` | Service signals initialization complete  |
| `0x20D`                         | retired | was SPAWN_CAPS_SYNC                      |
| `PROC_IPC_SPAWN_PATH_SYNC`      | `0x20E` | Spawn path, block until ready            |
| `0x20F`                         | retired | was SPAWN_PATH_CAPS_SYNC                 |
| `PROC_IPC_SUBSYSTEM_REGISTER_BROKER` | `0x210` | Register a subsystem broker         |
| `PROC_IPC_EXEC_HANDLER_REGISTER` | `0x211` | Register an executable-format handler   |
| `PROC_IPC_MODULE_META_DESC`     | `0x212` | Query module metadata by descriptor      |
| `PROC_IPC_SPAWN_WATCHED`        | `0x213` | Spawn; the caller is told of READY and exit |
| `PROC_IPC_CHILD_READY`          | `0x214` | Notify: a watched child is ready         |
| `PROC_IPC_CHILD_EXITED`         | `0x215` | Notify: a watched child ended            |
| `PROC_IPC_RESP`                 | `0x280` | Generic success response                 |
| `PROC_IPC_ERROR`                | `0x2FF` | Generic error response                   |
| `SVC_IPC_REGISTER_REQ`          | `0x220` | Register named service endpoint          |
| `SVC_IPC_LOOKUP_REQ`            | `0x221` | Look up named service endpoint           |
| `SVC_IPC_REGISTER_DESC_REQ`     | `0x222` | Register a name and class from a descriptor |
| `SVC_IPC_LOOKUP_CLASS_REQ`      | `0x223` | List the instances of a class            |
| `SVC_IPC_SUBSCRIBE_CLASS_REQ`   | `0x224` | Watch a class for arrivals and departures |
| `SVC_IPC_SUBSCRIBE_NAME_REQ`    | `0x226` | Watch a name for its binding             |
| `SVC_IPC_REGISTER_RESP`         | `0x2A0` | Register response                        |
| `SVC_IPC_LOOKUP_RESP`           | `0x2A1` | Lookup response                          |
| `PROC_IPC_DMA_MAP_BORROW_REQ`   | `0x230` | Map DMA borrow buffer                    |
| `PROC_IPC_DMA_SYNC_BORROW_REQ`  | `0x231` | Sync DMA borrow buffer                   |
| `PROC_IPC_DMA_UNMAP_BORROW_REQ` | `0x232` | Unmap DMA borrow buffer                  |
| `PROC_IPC_DMA_BORROW_RESP`      | `0x2B0` | DMA borrow success response              |
| `PROC_IPC_DMA_BORROW_ERROR`     | `0x2BF` | DMA borrow error response                |

The `PROC_SPAWN_PATH_FLAG_DETACH` flag on `PROC_IPC_SPAWN_PATH` skips the
ready-wait even for service/driver kinds.

#### `device-manager` — Hardware Discovery and Driver Lifecycle

- **Kind:** WASM service
- **Capabilities:** `ipc.basic`, `spawn.grant`, `svc.control`, `sysfs.register`
- **Requires:** `proc` endpoint
- **Registers:** `devmgr.inv` (inventory endpoint), `devmgr.query` (query endpoint)
- **Entry bindings:** `proc.endpoint`, `module.count`
- **Resources:** 64 stack pages, 64 heap pages

Coordinates early hardware startup in user space. A critical unit of the
supervisor's boot chain, spawned from its boot module after fs-manager,
fs-tmpfs and fs-init. Its event loops:

| Event loop            | Endpoint variable          | Purpose                 |
|-----------------------|----------------------------|-------------------------|
| `g_dm_ipc_loop`       | `g_dm.reply_endpoint`      | Main request/reply      |
| `g_dm_inventory_loop` | `g_dm.inventory_endpoint`  | PCI/ACPI device records |
| `g_dm_query_loop`     | `g_dm.query_endpoint`      | Mount and block queries |
| `g_dm_rules_loop`     | `g_dm.rule_reply_endpoint` | Rule file FS replies    |
| `g_dm_mount_loop`     | its own endpoint           | Mount requests to fs-manager |
| `g_dm_sv_loop`        | `g_dm.sv_endpoint`         | Supervisor name watch and submissions |
| `g_dm_spawn_loop`     | `g_dm.spawn_endpoint`      | Watched driver spawns   |
| `g_sysfs_loop`        | sysfs owner endpoint       | `/sys` subtrees of the registries |

**Phase state machine:**

```
HW_PHASE_INIT → HW_PHASE_SPAWN ⇄ HW_PHASE_IDLE → HW_PHASE_FAILED
```

In `HW_PHASE_SPAWN`, `next_spawn_target()` returns the next pending target
from this priority order: `HW_SPAWN_PCI_BUS`, `HW_SPAWN_ACPI_BUS`,
`HW_SPAWN_RULE_PATH`. When no targets remain, transitions to
`HW_PHASE_IDLE`. `HW_PHASE_FAILED` is entered from `HW_PHASE_INIT` when setup
fails, and from `HW_PHASE_SPAWN` when pci-bus cannot be spawned; a failed driver
spawn does not enter it.

**Spawn retry:** rule-path spawns retry up to 8 times; on exhaustion the spawn
is abandoned.

**NOTIFY_READY condition:** sent exactly once, when the endpoints and their
handlers are set up and before any rule is loaded or any device enumerated.

**Device records:** every PCI function, ACPI device, block device and volume
the inventory holds is one record in a growable table
(`device_manager_records.h`, an `idtable_t` with no record cap), named by
`(identity, generation)` ([Device Lifecycle](43-device-lifecycle.md),
"Device Records"): the identity is `pci:BB:DD.F`, `acpi:<namespace path>`, or
the block or volume `canonical_id`; the generation is the table's id for one
arrival, kept across republication and never handed out again. A record holds
its publisher's context, its payload, and the rule bookkeeping for it -- which
PCI and ACPI rules spawned a driver for it and which gave up on it, one bit
per rule index. Rule walks visit the records in publication (generation)
order.

- The PCI and ACPI payload (`pci_device_record_t`) carries bus/device/function,
  class/subclass/prog_if, vendor_id/device_id, io_port_base, mmio_hint, irq_pin,
  irq_hint, the `_HID` and flags of an ACPI device, six BARs, and the MSI and
  MSI-X capability offsets.
- The block payload (`block_device_record_t`) carries the published
  `wasmos_block_descriptor_t` (canonical id, unit, sector count, partition and
  filesystem identity) and hash_id (16-char hex prefix of SHA-256 of the
  canonical id); the volume payload carries its `wasmos_volume_descriptor_t`.

Device-manager IPC opcodes:

| Opcode                         | Value   | Meaning                                 |
|--------------------------------|---------|-----------------------------------------|
| `0x900`                        | retired | was DEVMGR_PUBLISH_DEVICE               |
| `DEVMGR_PCI_SCAN_DONE`         | `0x901` | pci-bus signals scan complete           |
| `DEVMGR_QUERY_MOUNT_REQ`       | `0x902` | Query one mount record by index         |
| `DEVMGR_PUBLISH_BLOCK_DEVICE`  | `0x903` | Block device registered by its driver   |
| `0x904`                        | retired | was DEVMGR_QUERY_BLOCK_MOUNT_REQ        |
| `DEVMGR_ACPI_SCAN_DONE`        | `0x905` | acpi-bus signals scan complete          |
| `DEVMGR_PUBLISH_DEVICE_DESC`   | `0x906` | PCI function descriptor from pci-bus    |
| `DEVMGR_PUBLISH_VOLUME`        | `0x907` | Volume registered by volume-manager     |
| `DEVMGR_UNPUBLISH_BLOCK_DEVICE` | `0x908` | Block device retired by its publisher  |
| `DEVMGR_UNPUBLISH_VOLUME`      | `0x909` | Volume retired by its publisher         |
| `DEVMGR_PUBLISH_ACPI_DEVICE_DESC` | `0x90A` | ACPI device descriptor from acpi-bus |
| `DEVMGR_MOUNT_INFO`            | `0x980` | Mount info response                     |
| `DEVMGR_QUERY_DONE`            | `0x981` | No record at the queried index          |
| `DEVMGR_UNPUBLISH_RESP`        | `0x982` | Retirement answer                       |

The device removal, subscription, and listing opcodes (`0x90B-0x90E`, `0x983`,
`0x984`, `0x9FF`) are declared for [Device Lifecycle](43-device-lifecycle.md).

Both bus services publish descriptors from transfer buffers they own, one slot
per device (see [Device Manager and Bus Enumeration](16-device-manager-and-bus-enumeration.md)).

#### `pci-bus` — PCI Config-Space Enumerator

- **Kind:** WASM service
- **Capabilities:** `pci.config`, `irq.route`, `mmio.map`, `inventory.device`
- **Registers:** `pci`
- **Entry bindings:** `proc.endpoint`

Performs a full PCI configuration space scan through the kernel's
`pci_config_read` / `pci_config_write` host calls, which hold a lock across the
mechanism-1 address/data port pair (0x0CF8/0x0CFC) so no access interleaves
with another, nor with the kernel's quiesce of a dead driver's function.

Scan scope: 256 buses × 32 devices × 8 functions. For each valid device
(vendor_id ≠ 0xFFFF), reads class/subclass/prog_if, vendor/device ID, all
six BARs with their sizes, the interrupt pin and line, and the MSI and MSI-X
capability offsets. Publishes each function as a
`wasmos_pci_device_desc_t` (`DEVMGR_PUBLISH_DEVICE_DESC`) to the `devmgr.inv`
endpoint.

Sends `DEVMGR_PCI_SCAN_DONE` after the last record, then calls
`PROC_IPC_NOTIFY_READY`, and stays resident to serve `pci`: MSI and MSI-X vectors,
bus mastering, and the INTx fallback for drivers.

#### `acpi-bus` — ACPI Namespace Device Publisher

- **Kind:** WASM service
- **Capabilities:** `mmio.map`, `pci.config`, `acpi.opregion`, `inventory.device`
- **Entry bindings:** `proc.endpoint`

Evaluates the ACPI namespace with uACPI and publishes each device whose `_HID` it
recognizes -- ISA/PNP devices on x86_64, the PL011 UART (`ARMH0011`) on aarch64
-- with its `_CRS` register windows and interrupt as a
`wasmos_acpi_device_desc_t` (`DEVMGR_PUBLISH_ACPI_DEVICE_DESC`), then sends
`DEVMGR_ACPI_SCAN_DONE`. It signals READY before the scan, so the scan is not on
the boot path. It stays resident afterwards, because it owns the descriptor
buffer device-manager reads. Details: [Device Manager and Bus
Enumeration](16-device-manager-and-bus-enumeration.md).

#### `fs-manager` — Virtual Filesystem Namespace Router

- **Kind:** WASM service
- **Capabilities:** `system.control`, `svc.control`, `sysfs.register`
- **Registers:** `fs.vfs` service endpoint

Routes virtual path requests to backend endpoints. It finds the backends through
the class `fs.backend` and holds up to 16 (`FS_BACKEND_CAP`), of two kinds:

| Backend kind          | Value | Description                            |
|-----------------------|-------|----------------------------------------|
| `FSMGR_BACKEND_BLOCK`  | 1     | Served from a block device (any volume) |
| `FSMGR_BACKEND_PSEUDO` | 2     | Served from anything else (initfs, tmpfs, sysfs) |

A kind says what a backend sits on, not which filesystem it serves and not which
volume it is: one `BLOCK` backend registers per mounted volume, and the
filesystem is the backend's `FS_TYPE_*` reported separately.

Fs-manager IPC opcodes:

| Opcode                            | Value   | Meaning                       |
|-----------------------------------|---------|-------------------------------|
| `FSMGR_IPC_BACKEND_INFO_REQ`      | `0x420` | fs-manager asks a backend for its kind, type, mount, and device |
| `FSMGR_IPC_CLONE_CWD_REQ`         | `0x421` | Clone current-directory state |
| `FSMGR_IPC_QUERY_MOUNTS_REQ`      | `0x422` | List active mount points      |
| `FSMGR_IPC_UNMOUNT_REQ`           | `0x423` | Remove a mount by path        |
| `FSMGR_IPC_MOUNT_REQ`             | `0x424` | Start a filesystem driver and mount it |
| `FSMGR_IPC_MOUNT_WAIT_REQ`        | `0x425` | Answered once a mount exists at a path |
| `FSMGR_IPC_LIST_OPEN_REQ`         | `0x426` | List open files               |
| `FSMGR_IPC_BACKEND_INFO_RESP`     | `0x4A0` | Backend information           |
| `FSMGR_IPC_CLONE_CWD_RESP`        | `0x4A1` | Clone response                |
| `FSMGR_IPC_QUERY_MOUNTS_RESP`     | `0x4A2` | Mount list response           |
| `FSMGR_IPC_UNMOUNT_RESP`          | `0x4A3` | Unmount response              |
| `FSMGR_IPC_MOUNT_RESP`            | `0x4A4` | Mount response, `arg1` = driver pid |
| `FSMGR_IPC_MOUNT_WAIT_RESP`       | `0x4A5` | The mount exists              |
| `FSMGR_IPC_LIST_OPEN_RESP`        | `0x4A6` | Open file records             |

#### `font-service` — TTF Font Renderer (Native Zig)

- **Kind:** native Zig service
- **Registers:** `font` service endpoint

Loads built-in TTF fonts from `fs.vfs` and serves glyph rasterization
requests. Uses the shared `libsys` event-loop pattern with intent-based
completion for outbound FS IPC calls.

#### `gfx-compositor` — Graphics Compositor (Native Zig)

- **Kind:** native Zig service
- **Registers:** `gfx` service endpoint

Owns all display policy: window layout, z-order, surface composition, input
routing. Writes to kernel-managed shared framebuffer handles via borrow
semantics. Pixel data never flows through IPC messages. See
`docs/architecture/20-graphics-framebuffer-and-compositor.md`.

#### `vt` — Virtual Terminal Multiplexer

- **Kind:** WASM service
- **Registers:** `vt` service endpoint

Multiplexes keyboard input and text output across 4 fixed slots (`VT_FIXED_SLOTS`), slot 0
being the graphical one, and any number of pseudo slots a terminal program opens.
Supports raw and canonical input modes.

VT IPC opcodes:

| Opcode                   | Value   | Meaning                             |
|--------------------------|---------|-------------------------------------|
| `VT_IPC_WRITE_REQ`       | `0x700` | Retired; output uses the console ring |
| `VT_IPC_READ_REQ`        | `0x701` | Read the reader's slot              |
| `VT_IPC_SET_ATTR_REQ`    | `0x702` | Set text attributes                 |
| `VT_IPC_SWITCH_TTY`      | `0x703` | Switch active TTY                   |
| `VT_IPC_GET_ACTIVE_TTY`  | `0x704` | Query active TTY index              |
| `VT_IPC_REGISTER_WRITER` | `0x705` | Register output writer              |
| `VT_IPC_SET_MODE_REQ`    | `0x706` | Set input mode (raw/canonical/echo) |
| `VT_IPC_SERIAL_INPUT_REQ` | `0x707` | Received serial bytes              |
| `VT_IPC_BIND_SERIAL_REQ` | `0x708` | Bind the serial console to a slot   |
| `VT_PTY_OPEN_REQ`        | `0x709` | Open a pseudo slot                  |
| `VT_PTY_INPUT_REQ`       | `0x70C` | Feed a pseudo slot input            |
| `VT_PTY_CLOSE_REQ`       | `0x70D` | Close a pseudo slot                 |
| `VT_PTY_STREAM_REQ`      | `0x70E` | Attach a pseudo slot's output ring  |
| `VT_PTY_WINSIZE_REQ`     | `0x70F` | Set a pseudo slot's window size     |
| `VT_IPC_GET_WINSIZE_REQ` | `0x710` | Read the caller's slot window size  |
| `VT_IPC_RESP`            | `0x780` | Response                            |
| `VT_IPC_INPUT_NOTIFY`    | `0x781` | Notify: input is available          |
| `VT_IPC_KEY_FORWARD`     | `0x782` | Notify: key event for the compositor |
| `VT_IPC_VIS_NOTIFY`      | `0x783` | Notify: slot 0 shown or hidden      |
| `VT_IPC_KLOG_NOTIFY`     | `0x784` | Notify: console records are pending |
| `VT_IPC_ERROR`           | `0x7FF` | Error                               |

`VT_PTY_ATTACH_REQ` (0x70A), `VT_PTY_FETCH_REQ` (0x70B) and `VT_PTY_DIRTY`
(0x785) are retired (doc 19, "Pseudo Slots").

Input mode flags: `VT_INPUT_MODE_RAW=0`, `VT_INPUT_MODE_CANONICAL=1<<0`,
`VT_INPUT_MODE_ECHO=1<<1`.

#### `supervisor` — Service Supervisor

- **Kind:** WASM service on the libsys event loop (`src/services/supervisor`)
- **Capabilities:** `system.control`, `spawn.grant`, `sysfs.register`
- **Registers:** `supervisor`
- **Spawned by:** kernel init, from its boot module, right after the process manager
- **Critical:** its own end is a kernel panic (see below)

The supervisor owns one fact for every unit handed to it: *it should be
running*. It spawns the unit, watches it, and restarts it or gives up on it by
the unit's policy. Nobody else restarts anything: device-manager keeps matching
devices to drivers and sysinit keeps reading its script, and both hand the
result to the supervisor instead of growing restart logic of their own. Policy
lives here, in user space; the kernel and the process manager supply only the
mechanism -- watched spawns, exit reasons, kill (see
[Process Model and IPC](09-process-and-ipc.md), "Watched Spawn").

**The boot chain is its own.** fs-manager, fs-tmpfs, fs-init and
device-manager are units the supervisor records itself, as `critical`, before
it takes any submission, and spawns in that order from their boot modules: the
unit path `module:<app name>` is a watched spawn with
`SPAWN_WATCH_FLAG_MODULE`, built from the in-memory image, since no filesystem
exists to read one from yet. fs-tmpfs precedes fs-init and device-manager
because mount points are its directories; nothing else depends on the order.
Their death is named like any critical unit's and ends the system; nothing
stands in for the filesystem or for device-manager.

**It is a separate service, not sysinit**, for three reasons. It must exist
before the first thing it supervises, and sysinit is read from `/wasmos` long
after device-manager has started drivers. It must never block, and sysinit is
a script runner whose commands wait. And sysinit is not a second bootstrap
coordinator (doc 03, invariant 1): it stays a client that turns `sysinit.rc`
into submissions.

**Units.** A unit is submitted with `SUPERVISOR_IPC_SUBMIT_REQ` as one spec
line, in a descriptor the submitter owns and lends READ:

```
<unit> <path> [restart=never|on-failure|always] [class=optional|required|critical]
              [tty=<slot>] [probe=<seconds>] [parent=<unit>] [-- <args>]
```

`<path>` is absolute, or `module:<app name>` for a boot module, which takes no
args and no tty pin.

A unit name is `template` or `template@instance`. The instance key names what
the unit serves -- a tty (`cli@tty1`), a device (`rtc@acpi:0070`) -- and is
derived from it, never allocated, so a restarted instance keeps its name. The
descriptor may carry a capability descriptor (I/O windows, IRQ lines, a DMA
window), which every spawn of the unit carries. A unit that asks for DMA must
name its PCI function (`DEVMGR_CAP_PCI_FUNCTION`) or it is refused
(`WASMOS_ERR_SUPERVISOR_DMA_CAPS`): a crashed driver may leave its device
bus-mastering, and only a named function is quiesced by the kernel at the
driver's end -- before its frames are recycled and before the supervisor hears
of the exit ([Capability and Policy](10-capability-and-policy.md), "Device
Quiesce"). The unit table is an idtable ([Kernel Object
Tables](35-kernel-object-tables.md)) in the supervisor's own heap: it grows with
the submissions, so the number of units is bounded by that heap alone, and a
submission is refused `WASMOS_ERR_SUPERVISOR_NO_SPACE` only when it cannot
grow. A unit's id, not its slot, is what a reply in flight finds it by, and a
retracted unit's id is never handed to the next unit; a retracted unit is
released at once, inside a walk of the table too, which idtable guarantees.
`SUPERVISOR_IPC_LIST_REQ` reports the units in submission order (sorted by id
once per listing, O(n log n)); a caller whose room was short (`count < total`)
asks again with room for `total`, as `svc list` does. `svc` asks three times;
a listing still short after that is reported as incomplete, and `svc status`
then does not claim that a unit missing from it does not exist.

**`/sys/units`.** The unit table is also a sysfs subtree
([sysfs](40-sysfs.md)): one directory per held unit, named by the unit name with
`/` written `%2F` and `%` written `%25`, holding `state`, `restart`, `pid` and `exit` (the reason and
status of the last end, `none` before one), each rendered from the unit when it
is read. A unit is registered when it is admitted and unregistered when it is
released; its id, never reused, is in the node's token, so a render for a
released unit answers "node gone". Registration and renders run through the
libsys sysfs owner helper on an owner endpoint of the supervisor's own. That
endpoint is in the select set of the supervisor's event loop, without being
one of the loop's endpoints: a render wakes the loop's park, and the owner
endpoint is served after every poll. Neither side waits for the other.

**Lifecycle.** Every spawn is a `PROC_IPC_SPAWN_WATCHED` whose notify
endpoint is the supervisor's own, one in flight at a time, so the spawn reply
precedes every event of the child. The earliest-submitted due unit is sent
first; one whose request cannot be sent waits `backoff_min_ms` without a
failure counted, and the next due unit is sent meanwhile. A unit moves through

```
spawn-due -> spawning -> starting --READY--> running --stable--> stable
                            |                    |                  |
                            +------ end ---------+------------------+--> by policy:
                                                                        spawn-due (restart)
                                                                        stopped | failed
```

and `stopping` once the supervisor has killed it; `degraded` holds a unit
whose parent will not run again (below). The policy
(`supervisor_unit.c`, host-tested) is plain data and decides every transition:

- **Failure** is any end other than a clean exit with status 0, judged by the
  exit reason (`PROC_EXIT_REASON_*`), and any end of an instance the
  supervisor killed. `on-failure` (the default) restarts failures only,
  `always` restarts every end, `never` none.
  An end with `PROC_EXIT_REASON_DEVICE_GONE` -- a driver whose device left --
  is still judged a failure; that it stops the unit whatever its policy, and
  that a removed device's unit is retracted with
  `SUPERVISOR_UNIT_FLAG_DEVICE_GONE`, is proposed ([Device
  Lifecycle](43-device-lifecycle.md), #718).
- **READY** means the unit's endpoint is live, nothing more. A unit with no
  READY within `ready_timeout_ms` (10 s) is killed, as a failure.
- **Stable** is READY plus `stable_ms` (10 s) survived, plus one liveness probe
  answered when the unit is probed. Only a stable run resets the backoff.
- **Backoff** before a restart starts at 250 ms, doubles, and is capped at
  30 s.
- **Restart intensity** is a sliding window: the fifth counted end within
  60 s gives up and the unit is `failed`, with one log line naming it and its
  last end. A stable run does not wipe the window; old ends age out of it.
- Every number is multiplied by kenv `supervisor.timescale` (1-100), which
  slow configurations raise instead of tuning each timeout.

**Parent links.** `parent=<unit>` binds a unit to a unit already held, for a
unit whose state cannot outlive its parent's instance -- state derived from
the parent that a new instance does not honour. When the parent's instance
ends and another follows (a restart), the child's running instance is killed
and respawned at once, without a backoff; when the parent stops or gives up,
the child is stopped and held `degraded` instead of restarting in a loop
behind it, and a unit submitted under a parent that is down starts degraded.
Neither end counts against the child's restart limit -- the failure was the
parent's -- and each travels one level per end: a child's own end tells its
children. A child waiting to be spawned is not held back while its parent
restarts: start order is still not a correctness property (doc 03, invariant
5), and the link governs lifetime, not order. A `critical` child stopped this
way ends the system like any end of it, so a chain is critical from the first
critical link down.

The link is the exception. A client that can rebind to a restarted provider
-- find it again by name, resend what was in flight -- survives the restart
with its sessions intact, and needs no parent; only a client that cannot is
bound. The links form a forest: a parent must be held when its child is
admitted (`WASMOS_ERR_SUPERVISOR_NO_PARENT` otherwise) and names are unique.

**Liveness.** A unit opts in by naming its event-loop endpoint in its READY
(`PROC_READY_FLAG_LIVENESS`). The supervisor sends `WASMOS_IPC_HEALTH_REQ` to it
every probe period (`probe=<s>`, default 10 s), one at a time, and the event loop
itself answers ([libsys](14-libsys-and-service-runtime.md)), so a loop parked in
a nested receive or stuck in a handler does not. A probe still unanswered when
the next one is due is a miss; three in a row and the unit is killed, a failure
like any other. Liveness is only "the loop turns": a unit waiting for its
dependencies is healthy, and is never killed for it.

**Classes.** `optional` (the default) and `required` units are restarted by
their policy; a required one also holds the boot milestone. A `critical` unit
is never restarted: its first end logs `[supervisor] critical unit <unit> died
(...)`, dumps the unit table to the kernel log, and runs the orderly shutdown,
then halts -- or reboots, with kenv `supervisor.on_critical=reboot`. A halt is
the default because it keeps the evidence. The supervisor itself is a critical
process in the kernel's sense (`process_set_critical`, set by kernel init): its
end is a kernel panic naming it, since nobody is left to run a shutdown.

**Boot milestone.** sysinit sends `SUPERVISOR_IPC_BOOT_SUBMITTED_REQ` when its
script has run; the units held then are the boot set. When every required or
critical one is *up* -- READY, and a probe answered when probed; not stable,
which would add 10 s to every boot -- the supervisor logs `[supervisor] boot
complete at <ms> ms: <n> required units up` once, or `[supervisor] boot
failed: required unit <unit> ...` when one fails first; of several failed
units it names the earliest submitted, the boot chain's root cause rather than
a unit that went down with it. This line, not "the
shell printed a prompt", is what the test harness waits for.

**Operator view.** `SUPERVISOR_IPC_LIST_REQ` writes one
`wasmos_supervisor_unit_record_t` per unit into a buffer the caller owns.
`SUPERVISOR_IPC_KILL_REQ` kills a unit's running instance by name; the end is
a failure and the policy applies. `SUPERVISOR_IPC_RETRACT_REQ` withdraws a unit
and every unit bound to it: their instances are killed, none is restarted, no
end is a failure, and each slot is freed when its instance has ended. A tree
holding a `critical` unit is refused whole (`WASMOS_ERR_SUPERVISOR_CRITICAL`).
`SUPERVISOR_IPC_STOP_REQ` ends a unit's instance without a restart and without
counting the end, and holds the unit `stopped`; its children are held
`degraded`. `SUPERVISOR_IPC_START_REQ` brings a stopped, failed or degraded
unit back as if newly submitted -- its backoff and intensity window cleared,
its restart count kept -- and its degraded children with it; a child under a
parent that is down is refused (`WASMOS_ERR_SUPERVISOR_PARENT_DOWN`). A stop,
like a retraction, is refused for a tree holding a `critical` unit. A stopped
unit stays recorded until it is started or retracted. The `svc` utility wraps
them: `svc submit <spec>`, `svc list`, `svc status <unit>`, `svc kill <unit>`,
`svc retract <unit>`, `svc stop <unit>`, `svc start <unit>`.

**Access.** Submitting, killing, retracting, stopping, starting and declaring
the boot set require the sender to hold `svc.control` (sysinit, device-manager,
fs-manager, vt, cli, workbench, `svc`); listing is open.
A submission that carries a capability descriptor also requires `spawn.grant`,
because the grants reach the process manager as the supervisor's own watched
spawn: the supervisor relays them only from a submitter the process manager
would accept them from directly (device-manager). The supervisor learns what
the sender holds from the kernel (`ipc_endpoint_has_cap` on the request's
source endpoint); see [Capability and Policy](10-capability-and-policy.md),
"Requester Checks".

**Clients rebind; endpoints are not preserved.** A restarted unit is a new
process with a new endpoint, registered under the same name. Its clients see
`WASMOS_IPC_HANGUP` from the old one and rebind through a name watch (the vt
for `kbd`, the compositor for `mouse`), or look the name up per request (`date`
for the clock). A client whose session cannot be rebuilt in place ends with
its provider instead: a shell whose vt hangs up exits with `WASMOS_PEER_GONE`,
and the supervisor (`cli@tty1`, `restart=always`) or the new vt starts a fresh
one. Endpoint identity across a restart would preserve nothing a
client could use: open files, borrows and sessions are gone with the old
process either way.

A synchronous call whose server ends before answering returns
`WASMOS_PEER_GONE` (`wasmos_ipc_call`, `wasmos_sys_ipc_call_native`, the
AssemblyScript `ipc.call`): it registers an await on the server first
(`ipc_peer_await`, [Process Model and IPC](09-process-and-ipc.md), "Peer
Hangup"), so the server's end is reported on the reply endpoint even if it
never answered, and the call stops on that hangup instead of discarding it
with the other stray messages. An IPC future on a libsys event loop is
rejected with `WASMOS_PEER_GONE` the same way: its send registers the await,
and the loop's dispatch rejects every future addressed to the server whose
hangup it receives ([doc 32 §51](32-coroutines-futures-promises.md)). A client
of a restarted provider cannot hang on its last request.

What each client of a supervised provider does when it restarts:

| Provider | Client | On the provider's restart |
|---|---|---|
| `vt` | `cli@tty1` | exits `WASMOS_PEER_GONE`; restarted (`restart=always`) |
| `keyboard` | vt | rebinds through a name watch on `kbd` |
| `mouse` | gfxcomp | rebinds through a name watch on `mouse` |
| `fontsvc` | gfxcomp | rebinds through a name watch on `font` |
| `fontsvc` | libui apps | the next text call fails `WASMOS_PEER_GONE`; the window closes (`ui_context_t.peer_gone`) and the app exits |
| `gfxcomp` | libui apps | the hangup on the event endpoint closes the window; the app exits `WASMOS_PEER_GONE` |
| `gfxcomp`, `fontsvc` | `workbench` | exits as above; a unit with `restart=always`, so it comes back |
| `rtc` | `date` | looks it up per run |
| `rtc` | `workbench` | follows `rtc` by name watch; a failed read drops the endpoint until the next binding |
| `virtio_rng@pci:*` | entropy users | look up `virtio-rng` / `hrng` per request |
| `virtio_blk@pci:*` | fs-wfs on a whole disk | follows the disk's `block` instance through class events and moves its request grant to the new instance; the mount, open files and fs-wfs itself carry over, and I/O in flight or asked for while the driver is down is held and resent to the new instance (`WASMOS_ERR_BLOCK_DEV_GONE` only once `WASMOS_BLOCK_HOLD_MS` pass without one) |
| `virtio_blk@pci:*` | fs-fat on a whole disk | as fs-wfs: follows the `block` instance and holds I/O across the restart (`fat_block.h`); the mount, open files and fs-fat itself carry over |
| `virtio_blk@pci:*` | partition-manager | follows the disk's `block` instance through hangups and class events, holds the transfers the ended driver had and those asked for meanwhile, and rebinds the disk to the new instance and resends them there; its partitions and the mounts on them carry over |
| `virtio_blk@pci:*` | volume-manager | probes only at arrival and rescan; forgets the ended instance's buffer grants on REMOVE |
| `virtio_net@pci:*` | net-stack | keeps `eth0`, its addresses and its sockets, and rebinds it to the successor registering the same `net.ifc` instance; a frame sent meanwhile is lost |
| `fs_<type>@<mount>` | fs-manager | drops the mount on the backend's REMOVE and restores it when the successor registers; files open on it are lost (`WASMOS_ERR_FS_BAD_FD`) |
| `logger` | (none) | a restart continues `/var/log/messages` from the position kept in kenv `logger.seq` |
| boot chain | everyone | `critical`: never restarted, its end halts |

calculator and gfx_smoke are demo and test apps started once with `spawn`; they
exit with the compositor and are not started again.

| Opcode | Value | Meaning |
|---|---|---|
| `SUPERVISOR_IPC_SUBMIT_REQ` | `0x1000` | Hand a unit over; answered once recorded, before it is spawned |
| `SUPERVISOR_IPC_LIST_REQ` | `0x1001` | Write the unit table into the caller's buffer |
| `SUPERVISOR_IPC_BOOT_SUBMITTED_REQ` | `0x1002` | The boot set is complete |
| `SUPERVISOR_IPC_KILL_REQ` | `0x1003` | Kill a unit's instance; its end is a failure |
| `SUPERVISOR_IPC_RETRACT_REQ` | `0x1004` | Withdraw a unit and the units bound to it; nothing is restarted |
| `SUPERVISOR_IPC_STOP_REQ` | `0x1005` | Stop a unit without a restart or a failure; its children are degraded |
| `SUPERVISOR_IPC_START_REQ` | `0x1006` | Start a stopped, failed or degraded unit and its degraded children |
| `SUPERVISOR_IPC_RESP` | `0x1080` | Success response |
| `SUPERVISOR_IPC_ERROR` | `0x10FF` | Refused: `arg0` = packed `WASMOS_ERR_SUPERVISOR_*` code |

Not built: a one-step operator restart (stop, then start); retraction of a submitter's units
when it dies; liveness for the boot services; a guard against reboot loops under
`on_critical=reboot`. They are tracked in #321, #323, #324 and #325.

#### `sysinit` — Late-Boot Service Launcher

- **Kind:** WASM service on the libsys event loop
- **Entry bindings:** `proc.endpoint`

Intentionally narrow: reads `/wasmos/system/sysinit.rc` and runs it with the
`wasmos_script` engine, resumably, from its event loop. The script hands the
long-running services to the supervisor:

```
service <unit> <path> [restart=...] [class=...] [tty=<slot>] [-- args]
```

finds the supervisor by name watch, and continues once the unit is accepted --
not once it is up -- so no line waits for a service. `spawn` starts a process
without supervising it (gfx_smoke, calculator, chardevc), `exec` runs one to its end
(`mkdir -p /var/log /tmp`), and `wait-svc <name>` waits, bounded, for a name to be
registered. At the end of the script sysinit sends
`SUPERVISOR_IPC_BOOT_SUBMITTED_REQ` and stays parked on its event loop.

Every service the script starts follows its peers by name, so the order of the
`service` lines is not a correctness property. Kernel init spawns sysinit once
fs-manager reports `/wasmos` mounted (`FSMGR_IPC_MOUNT_WAIT_REQ`), the one real
precondition: its image lives there.

#### `logger` — Kernel Log to `/var/log/messages`

- **Kind:** WASM async service (`async_initialize`, `src/services/logger`)
- **Entry bindings:** `proc.endpoint`

Appends the kernel log to `/var/log/messages` on the tmpfs root. It pages the
kernel's kmsg ring with `kmsg_read` from the oldest retained byte, so the file
starts with the boot, and subscribes its reply endpoint with `kmsg_subscribe`,
so the kernel wakes it with `WASMOS_IPC_KMSG_NOTIFY` once per batch of appends
([Diagnostics](25-diagnostics-status.md)). Between batches it is parked on its
event loop. Opens and writes go to fs-manager as requests of the libsys fs
layer on its loop's fs channel (`wasmos_sys_wasm_fs_*_async`), and the ready
notification the process manager
waits for is a future too: the service makes no blocking call.

Kernel log the ring overwrote before it was read is replaced by a
`[logger] N bytes ... lost` line. The file is capped at 1 MiB written per
logger instance and then truncated, with a line saying so. A write that fails
ends the service with one kernel-log line rather than a retry, because its own
message would wake it into the same failure.

#### `audio` — Audio Service

- **Kind:** WASM service (Zig), entry `async_initialize`; a supervisor unit
  started by `sysinit.rc`, restart on failure
- **Registers:** class `audio`; subscribes to class `pcm`

Converts and mixes every client stream into one device stream on the first
`pcm` provider ([Audio](39-audio.md)).

#### `cli` — Interactive Shell

- **Kind:** WASM service
- **Entry bindings:** `proc.endpoint`

Interactive shell over `proc` and `fs.vfs`. Built-in commands: `help`,
`kmaps`, `ls`, `cd`, `pwd`, `script`, `source`, `spawn`, `export`, `set`, `echo`,
`tty`, `exit`, `halt`, `reboot`. Anything else, `ps`, `cat` and `mount` included,
is a program found through `PATH`
([CLI and User Space](23-cli-and-user-space.md)).

#### Other Services

These have documents of their own or are described in their source.

| Service | Role | Capabilities | Registers |
|---|---|---|---|
| `volume-manager` (Zig) | publishes every filesystem found on a block device as a volume ([Volume Manager](37-volume-manager.md)) | `ipc.basic`, `svc.class`, `inventory.storage` | `volume`, class `volume` |
| `net-stack` (native) | lwIP network stack ([Networking](22-networking-virtio-net-and-stack.md)) | `ipc.basic` | `net.stack` |
| `midi` (Zig) | synthesizes MIDI files into an audio stream ([Audio](39-audio.md)) | `ipc.basic`, `svc.class` | class `midi` |
| `keyring` | loads the trusted package-signing keys ([Capability and Policy](10-capability-and-policy.md)) and answers the TLS CA roots | `ipc.basic`, `keyring.register` | `keyring` |
| `appreg` | registry of installed applications ([CLI and User Space](23-cli-and-user-space.md)) | `ipc.basic`, `svc.class` | `appreg`, class `apps` |
| `workbench` (kind `app`) | desktop shell ([Graphics](20-graphics-framebuffer-and-compositor.md)) | see its `linker.metadata` | `workbench` |
| `filechooser` (kind `app`) | system file chooser ([Graphics](20-graphics-framebuffer-and-compositor.md)) | see its `linker.metadata` | `filechooser` |
| `script-broker` | subsystem broker for `#!` scripts | `subsystem.register` | nothing |

**The keyring's TLS CA roots.** The keyring is the system's trust authority
for TLS too. Before it registers its name it reads the CA bundle
`/wasmos/system/net/certificates/ca-certs.pem` (one `FS_IPC_READ_PATH_REQ` of
the libsys fs layer on its loop's fs channel, into a 1 MiB heap buffer; a read
that fails for want of a resource -- a full queue, a busy or not yet ready
backend -- is made again up to five times in all, 50 ms apart and doubling, the pause a timeout
of its event loop), decodes each `CERTIFICATE` block to DER
(`keyring_pem_next_cert`, linear in the bundle's length; blocks of other
labels are passed over, malformed `CERTIFICATE` blocks skipped and counted in
the log) and keeps the roots in its own heap: a `wasmos_keyring_ca_store_t`
header (format version, generation, count, size), a table of
`wasmos_keyring_ca_root_t` offset/length entries, then the DER, in bundle
order (`wasmos_driver_abi.h`). `KEYRING_IPC_CA_ROOTS_REQ` names a transfer
buffer the requesting process owns and lends the keyring WRITE (`arg0` buffer,
`arg1` offset, `arg2` size, like `KEYRING_IPC_LIST_REQ`); the keyring checks
the sender lent it (`xfer_buffer_lent_by`) -- as it does for every request
that names a buffer, WRITE for LIST and CA_ROOTS and READ for a change's
payload, since it holds borrows of many processes at once and buffer ids are
not secret -- writes the store whole when it
fits and nothing otherwise, and answers the bytes written and the store's
size, so a caller whose buffer was too small asks again with one of that
size. The keyring keeps nothing of a request, and each process holds its own
copy: a keyring that ends takes nothing from its clients, and no process can
change what another trusts. The request needs no capability (doc 10). The
store is loaded once per keyring start (generation 1), by one READ_PATH on
the keyring's fs channel ([Completion Channels](33-completion-ports.md),
"First User: fs-manager"), where nothing is refused for want of room, so the
read is never made again. A bundle that is absent, empty, larger than the
buffer or without a root that decodes, or a read that fails, leave no store, logged with the reason, and the
request answers `WASMOS_ERR_KEYRING_NO_CA_ROOTS`. libtls.wlp's system trust load is the client
([Dynamic Libraries](41-dynamic-libraries.md), "Native-Backed Libraries");
net-stack still reads the bundle itself (#175 P4).

---

### Rule System

Device-manager loads udev-style rule files to drive driver selection. The rule
parser is in `src/services/device_manager/device_manager_rules.c`.

#### Rule File Locations

| Path                                      | When loaded                               | Effect                       |
|-------------------------------------------|-------------------------------------------|------------------------------|
| `/init/devmgr/rules/default.rules`        | Bootstrap; loaded from initfs             | In force until the next load |
| `/wasmos/system/devmgr/rules/default.rules` | After `boot_mount_ready`; loaded from FAT | Replaces every rule table    |

Both files use the filename `DEVMGR_RULE_FILE = "default.rules"`.
Rule text buffer cap: `DEVMGR_RULE_TEXT_CAP = 16384` bytes per file.

#### Rule Families and Capacity

| Family                | Constant                    | Capacity | Triggered by         |
|-----------------------|-----------------------------|----------|----------------------|
| `boot` / always-spawn | `ALWAYS_SPAWN_RULE_CAP = 8` | 8 rules  | `SUBSYSTEM=="boot"`  |
| `block`               | `BLOCK_FS_RULE_CAP = 8`     | 8 rules  | `SUBSYSTEM=="block"`, `"partition"`, `"volume"` |
| PCI match             | `PCI_MATCH_RULE_CAP = 32`   | 32 rules | `SUBSYSTEM=="pci"`   |
| ACPI match            | `ACPI_MATCH_RULE_CAP = 32`  | 32 rules | `SUBSYSTEM=="acpi"`  |

#### Rule Syntax

One rule per line, comma-separated clauses. Comments start with `#`.

| Operator       | Meaning                |
|----------------|------------------------|
| `KEY=="value"` | Match condition        |
| `KEY="value"`  | Assign metadata output |
| `KEY+="value"` | Append action          |

Recognized keys:

| Key              | Applies to | Meaning                                |
|------------------|------------|----------------------------------------|
| `SUBSYSTEM`      | All        | `"boot"`, `"pci"`, `"acpi"`, `"block"`, `"partition"`, `"volume"` |
| `ATTR{class}`    | pci, acpi  | Class code (hex)                       |
| `ATTR{subclass}` | pci, acpi  | Subclass code (hex)                    |
| `ATTR{prog_if}`  | pci        | Programming interface (hex)            |
| `ATTR{vendor}`   | pci        | Vendor ID (hex)                        |
| `ATTR{device}`   | pci        | Device ID (hex)                        |
| `ATTR{bus}`      | pci        | Bus number (hex)                       |
| `ATTR{slot}`     | pci        | Slot number (hex)                      |
| `ATTR{function}` | pci        | Function number (hex)                  |
| `ATTR{hid}`      | acpi       | `_HID` of the device                   |
| `ATTR{io}`       | acpi       | I/O port base (hex)                    |
| `ATTR{console}`  | acpi       | `1`: the device the SPCR table names as console |
| `ATTR{unit}`     | block, partition | Unit number (decimal) or `"any"` |
| `DRIVER`         | block, partition | Backend: `ata` or `virtio-blk`   |
| `ATTR{scheme}`   | block, partition | Partition table scheme           |
| `ATTR{type}`, `ATTR{partuuid}`, `ATTR{partlabel}`, `ATTR{name}` | partition | Partition identity ([Partition Manager](36-partition-manager-and-block-identity.md)) |
| `ATTR{fstype}`, `ATTR{label}`, `ATTR{uuid}`, `ATTR{boot}`, `ATTR{system}` | volume | Volume identity ([Volume Manager](37-volume-manager.md)) |
| `ENV{MOUNT}`     | boot, block, partition, volume | Mount path; required with `ENV{FSTYPE}` |
| `ENV{FSTYPE}`    | boot, block, partition, volume | Filesystem to mount through fs-manager, instead of `RUN+=` |
| `ENV{RO}`        | boot, block, partition, volume | `1`: mount read-only, as `ro=1` in the mount request; needs `ENV{FSTYPE}`, and a line with `RUN+=` and `ENV{RO}="1"` is refused; `0` or absent: writable; any other value, or the key on a pci or acpi rule, refuses the line ([Filesystem Stack](18-filesystem-stack.md), "Read-Only Mounts") |
| `ENV{RESTART}`   | pci, acpi  | `never`, `on-failure` or `always`: hand the driver to the supervisor |
| `RUN+=`          | All        | Driver/service path to spawn           |

Wildcards: `ATTR{class}` etc. that are absent default to `MATCH_ANY_U8=0xFF`
or `MATCH_ANY_U16=0xFFFF`. Unknown or malformed lines are skipped, as are
lines that name both `RUN+=` and `ENV{FSTYPE}` or neither.

An ACPI or PCI rule with `ENV{RESTART}` is not spawned by device-manager: it
is submitted to the supervisor as the unit `<template>@acpi:<io base>`
(`rtc@acpi:0070`) or `<template>@pci:<bus>:<device>.<function>`
(`virtio_rng@pci:00:04.0`; a device with a memory window and no I/O port is named
by that window's base), with the rule's arguments and the grants a direct
spawn would carry -- for a PCI driver including its function, which the kernel
quiesces whenever the driver ends -- and the supervisor's reply retires the
rule. Any other value rejects the line rather than running the driver
unsupervised. The shipped rules set `on-failure` for rtc, keyboard, mouse,
virtio-input, virtio-rng, virtio-gpu, virtio-snd and ac97, and for virtio-net,
virtio-blk and ata, whose clients follow a restart. While
device-manager follows the supervisor, a rule with the key waits for the
supervisor's name to bind; that matters for the bootstrap rules, which fire
before it has. A rule without the key spawns directly, as does one whose
submission cannot be sent, or every such rule when device-manager could not
start following the supervisor. A direct spawn of a PCI driver is a watched spawn
whose descriptor names the function too, so it is quiesced at its end.

#### Shipped Rule Files

The x86_64 files are shown, without comments. The sources are
`scripts/initfs/devmgr/rules/default.<arch>.rules` and
`scripts/system/devmgr/rules/default.<arch>.rules`.

**`/init/devmgr/rules/default.rules`** (bootstrap rules):
```
SUBSYSTEM=="boot", RUN+="system/services/net_stack.wap"
SUBSYSTEM=="boot", RUN+="system/drivers/chardev_server.wap"
SUBSYSTEM=="boot", RUN+="system/drivers/partition_manager.wap"
SUBSYSTEM=="boot", RUN+="system/services/volume_manager.wap"
SUBSYSTEM=="pci", ATTR{class}=="0x01", ATTR{subclass}=="0x01", ENV{RESTART}="on-failure", RUN+="system/drivers/ata.wap"
SUBSYSTEM=="volume", ATTR{boot}=="1", ENV{MOUNT}="/boot", ENV{FSTYPE}="fat", ENV{RO}="1"
```

**`/wasmos/system/devmgr/rules/default.rules`** (system rules, excerpt):
```
SUBSYSTEM=="volume", ATTR{uuid}=="49d6938d", ENV{MOUNT}="/user", ENV{FSTYPE}="fat"
SUBSYSTEM=="pci", ATTR{class}=="0x03", ATTR{subclass}=="0x00", ATTR{prog_if}=="0x00", RUN+="system/drivers/fbpci.wap"
SUBSYSTEM=="acpi", ATTR{class}=="0x07", ATTR{subclass}=="0x00", ATTR{io}=="0x3F8", RUN+="system/drivers/uart16550.wap"
SUBSYSTEM=="acpi", ATTR{class}=="0x07", ATTR{subclass}=="0x00", ATTR{console}=="1", RUN+="system/drivers/uart16550.wap"
SUBSYSTEM=="acpi", ATTR{class}=="0x09", ATTR{subclass}=="0x00", ENV{RESTART}="on-failure", RUN+="system/drivers/keyboard.wap"
SUBSYSTEM=="pci", ATTR{class}=="0x02", ATTR{subclass}=="0x00", ATTR{vendor}=="0x1AF4", ENV{RESTART}="on-failure", RUN+="system/drivers/virtio_net.wap"
SUBSYSTEM=="pci", ATTR{vendor}=="0x1AF4", ATTR{device}=="0x1003", RUN+="system/drivers/virtio_serial.wap"
SUBSYSTEM=="pci", ATTR{vendor}=="0x1AF4", ATTR{device}=="0x1005", ENV{RESTART}="on-failure", RUN+="system/drivers/virtio_rng.wap"
SUBSYSTEM=="boot", ENV{MOUNT}="/home/user", ENV{FSTYPE}="tmpfs"
```

The system file also carries the wfs volumes, `mouse`, `rtc`, `virtio_blk`,
`virtio_snd`, `ac97`, `virtio_gpu`, and `framebuf`. The build appends the
configured aarch64 RTC rule and the sysfs mount of `/sys`
(`scripts/system/BUILD.py`). On aarch64 the bootstrap file starts `virtio_blk`
instead of `ata`, and the system file starts `pl011`, `fbramfb`, and
`virtio_input` instead of the PC devices.

---

### Bootstrap Startup Chain

```
kernel init
  ├─ process-manager            (kernel-hosted)
  └─ supervisor                 (boot module; marked critical)
       ├─ fs-manager            critical unit, from its boot module; "fs.vfs"
       ├─ fs-tmpfs              critical; the tmpfs root, mount points are its directories
       ├─ fs-init               critical; the initfs listing
       └─ device-manager        critical
            ├─ pci-bus, acpi-bus     publish device records -> devmgr.inv
            ├─ initfs rules          ata or virtio_blk, partition-manager,
            │                        volume-manager, fs-fat mount=/boot,
            │                        fs-wfs mount=/wasmos, net-stack, chardev
            └─ /wasmos rules         once /wasmos is mounted: drivers spawned
                                     watched, or (ENV{RESTART}) submitted to
                                     the supervisor as units; a copy of the
                                     /boot rule stands down if /boot is in

kernel init (once fs-manager answers FSMGR_IPC_MOUNT_WAIT_REQ for /wasmos)
  └─ sysinit                    from /wasmos
       └─ /wasmos/system/sysinit.rc
            ├─ service vt, keyring, logger, audio, midi, fontsvc, gfxcomp, appreg,
            │          workbench, filechooser, cli@tty1  -> supervisor
            ├─ spawn chardevc, gfx_smoke, calculator; exec mkdir, ln
            └─ SUPERVISOR_IPC_BOOT_SUBMITTED_REQ  -> "[supervisor] boot complete"
```

Only the filesystem itself -- fs-manager, fs-tmpfs and fs-init -- has to be
started from boot modules (`SPAWN_WATCH_FLAG_MODULE`): nothing can be read by
path before it exists. device-manager may be started either way. Every driver a
rule names is spawned by PATH through fs-manager, from `/init` before `/wasmos`
is mounted and from `/wasmos` afterwards unless it is an initfs module, so a driver the boot depends on must be
in the initfs, image and rule both; the `/boot` rule's `fs_fat` is the
initfs copy whichever bootstrap volume mounts first. A PCI, ACPI or block-filesystem
rule driver is spawned with `PROC_IPC_SPAWN_WATCHED` (path, startup args, and a
capability descriptor with every declared window and the PCI function, empty
for a filesystem), which never takes the process manager's single ready-gated
spawn slot that kernel init holds while sysinit starts; device-manager does
not wait on it, and retires the rule when the child's `PROC_IPC_CHILD_READY` arrives,
retries it when the child exits first, and gives the device up when neither
happens within 5 s -- a driver still running is never spawned a second time.
pci-bus and acpi-bus are still started by boot-module index.

Kernel init waits for exactly one thing: `/wasmos` mounted, because sysinit's
image is on it. It subscribes to `fs.vfs`, sends the mount wait to fs-manager,
and panics with `init_no_system_mount` if no answer comes within 60 s of the
supervisor's spawn, after logging the `system.volume` uuid it looked for. device-manager's READY says its endpoints are live, like
every service's; it is not a milestone anyone waits on.

---

### Named Service Endpoint Registry

A provider registers a name, which has one holder, or an instance of a class,
which may have many.

| Name            | Registered by    | Purpose                                    |
|-----------------|------------------|--------------------------------------------|
| `ata`           | `ata`            | ATA block device                           |
| `partition`     | `partition-manager` | Partition table service                 |
| `volume`        | `volume-manager` | Volume service                             |
| `pci`           | `pci-bus`        | Interrupt vectors and bus mastering        |
| `devmgr.inv`    | `device-manager` | Device inventory endpoint for bus services |
| `devmgr.query`  | `device-manager` | Mount/block query endpoint for drivers     |
| `fs.vfs`        | `fs-manager`     | Unified virtual filesystem namespace       |
| `initfs.rules`  | `fs-init`        | Initfs filesystem                          |
| `virtio.net`    | `virtio-net`     | Network interface driver                   |
| `net.stack`     | `net-stack`      | Sockets, interfaces, name resolution       |
| `virtio-rng`    | `virtio-rng`     | VirtIO hardware entropy provider           |
| `chardev`       | `chardev-server` | One-byte loopback device                   |
| `kbd`, `mouse`  | PS/2 or virtio-input driver | Input events                    |
| `sin`           | `uart16550` or `pl011` | Console serial port                  |
| `rtc`           | the RTC driver   | Real-time clock                            |
| `fb`            | the framebuffer driver | Text framebuffer                     |
| `display`       | `virtio_gpu`     | Display presenter                          |
| `font`          | `font-service`   | Font rasterization                         |
| `gfx`           | `gfx-compositor` | Graphics compositor                        |
| `vt`            | `vt`             | Virtual terminal multiplexer               |
| `supervisor`    | `supervisor`     | Unit submission, listing, and control      |
| `keyring`       | `keyring`        | Trusted package-signing keys, TLS CA roots |
| `appreg`        | `appreg`         | Installed applications                     |
| `workbench`     | `workbench`      | Application catalog and launch             |
| `filechooser`   | `filechooser`    | File chooser dialog                        |

| Class        | Providers                                       |
|--------------|-------------------------------------------------|
| `block`      | `ata`, `virtio-blk`, `partition-manager`        |
| `volume`     | `volume-manager`                                |
| `fs.backend` | `fs-fat`, `fs-wfs`, `fs-init`, `fs-tmpfs`, `fs-sysfs` |
| `net.ifc`    | `virtio-net`                                    |
| `hrng`       | `virtio-rng`                                    |
| `pcm`        | `virtio_snd`, `ac97`                            |
| `audio`      | `audio`                                         |
| `midi`       | `midi`                                          |
| `apps`       | `appreg`                                        |
| `sysfs`      | `fs-sysfs`                                      |

---

### Device-Manager Design Direction

The current device-manager is a functioning bootstrap sequencer with a
rule-engine and in-memory device registry. The planned direction (from
`03-architectural-direction.md`) is a full MINIX-style device manager:

- **Bus-agnostic discovery.** PCI and ACPI already publish normalized records.
  USB and virtual providers follow the same contract.
- **Supervised driver lifecycle.** device-manager matches; the supervisor
  restarts. A rule names a restart policy and device-manager submits the
  driver as a unit (see "Rule Syntax", `ENV{RESTART}`). Clients rebind by name
  on hangup; endpoint identity is not preserved across a restart (see the
  supervisor). A DMA-capable PCI driver is supervised with its function in
  its grants, which the kernel quiesces at the driver's end; every shipped
  PCI driver rule except those of the framebuffer drivers and virtio-serial names
  a restart policy.
- **Dynamic mount policy.** Mount assignments are rule outcomes, not
  compile-time constants. `fs-manager` remains the namespace router.
- **Unified block-device identity.** All transports normalize to
  `block:<parent-address>:<unit>` canonical IDs.

What is **not yet implemented**: liveness probes for drivers, retraction of a unit
on device removal ([Device Lifecycle](43-device-lifecycle.md)), IRQ bind/unbind delegation to driver endpoints.

DMA-specific design details are tracked in `docs/architecture/12-dma-transfers.md`.

---

### Orderly Shutdown

Shutdown is the counterpart of the readiness handshake, not a new mechanism.
Startup is `spawn` -> `PROC_IPC_NOTIFY_READY` -> the spawner unblocks; shutdown is
a notification -> the participant quiesces -> it answers. The process manager owns
both, because it already owns process lifecycle, the service registry, and the
spawn order.

```
halt/reboot  ->  kernel_system_shutdown  ->  PM steps the sequence  ->  poweroff
                  |
                  +-- WASMOS_IPC_SHUTDOWN_REQ (arg0 = halt | reboot)  -> participant
                  +-- WASMOS_IPC_SHUTDOWN_DONE                        <- participant
```

**The opcodes sit above every subsystem range** (`abi/opcodes.yaml`, subsystem
`system`, 0xff00-0xffff), because the request arrives on the PARTICIPANT's own
endpoint. A subsystem-scoped value would collide there -- `gfx` and
`proc_manager` both own 0x200 -- which is the same reason the kernel's IRQ
(0xff00) and MSI (0xff01) events already live in that band.

**Ordering is the substance of the design.** A participant may need its
dependencies alive while it quiesces: `fs-wfs` writes its superblock through the
block driver, which needs the ATA driver. Shutdown therefore runs in reverse
dependency order.

- **Declared dependencies** decide it. Each participant comes before every
  participant it needs, directly or through processes that are not
  participants themselves. "Needs" are the `[deps]` `needs` records in each
  `.wap` ([Runtime and Packaging](13-runtime-and-packaging.md)), resolved to the
  processes holding the named service or class (`shutdown_order.c`,
  host-tested). The PM logs the result, `[pm] shutdown: order N: <name> (pid)`.
- **Reverse spawn order** breaks ties: among participants free to go next the
  highest pid goes first, and a cycle of needs is broken the same way. `pid` is
  monotonic and never reused within a boot, so descending pid is reverse spawn
  order. Start order is not a dependency order once units start concurrently,
  which is why it is only the tie-break.

**Participation is opt-in**, declared as `WASMOS_SVC_FLAG_WANTS_SHUTDOWN` in the
`flags` field of `svc_register_desc_t`. The service registry supplies both the
filter and the endpoint to send to; an app registers no service name, so registry
membership already excludes the kinds that hold nothing.

Opt-in follows from the ordering. Notifying participants one at a time means each
costs its deadline, so a participant with nothing to persist would spend one
saying so. Of the registered services only some run on the
shared async runner that could answer for free, so notifying all of them would
cost a deadline for each of the others at every halt. A service declares the flag when something it
holds must reach a device before power is cut. That is `fs-wfs` and `fs-fat`
today.

**The sequence is bounded and best-effort.** Each participant has a deadline
(`WASMOS_PM_SHUTDOWN_DEADLINE_MS`, 8 s); one that does not answer is passed over and
the machine still halts. The deadline therefore bounds each obligation below: a
participant passed over while still writing loses power mid-write, so an
obligation is sized to finish well inside it. This is safe because of the flag it exists to set: an
unflushed WFS volume mounts read-only on the next boot rather than serving
inconsistent metadata, so a missed shutdown costs writability, never integrity.
Best-effort shutdown is possible *because* crash safety does not depend on it.

**The halting process does not drive the sequence.** The replies arrive on the
PM's own endpoint and only its dispatch loop drains them, so the sequence is a
state machine stepped once per dispatch (`process_manager_shutdown.c`); blocking
inside a step would deadlock against the reply it blocks for. The host call arms
the request and PARKS until the PM powers the machine off, in slices on a
private endpoint it never publishes (`kernel_system_shutdown`,
`ipc_endpoint_wait_for`), giving up and powering it off itself if the sequence
makes no progress for two deadlines -- halt always halts. It parks rather than
yielding because a yielding caller stays runnable: on a single CPU the
scheduler then has no reason to run the PM, and the sequence never starts.

**The console is written out before the power goes.** Once a vt owns the
console, kernel output reaches the console UART only when the vt drains its console ring,
and the sequence's last lines (a participant's result, `[pm] shutdown: complete`)
are written just before the power-off. After the last participant the PM keeps
stepping until `console_ring_drained()` reports the ring empty, bounded by
`WASMOS_PM_SHUTDOWN_DRAIN_MS` (1 s), so a vt that has stopped delays the halt but never
prevents it. The halting process's own fallback power-off does not wait: it runs
only when the sequence has already stalled.

Per-participant obligations:

| participant | on `SHUTDOWN_REQ` |
|---|---|
| `fs-wfs` | write the superblock with `state = WFS_STATE_CLEAN` and the free counters reconciled against the bitmaps |
| `fs-fat` | finish every request already accepted, then flush the device's write cache (`BLOCK_IPC_FLUSH_REQ`); it buffers no sector itself, and the FSInfo free count is written with each allocation change |
| everything else | does not declare the flag, and is not notified |

The block drivers beneath the filesystems need no obligation: the filesystem goes
down first, and its last write has completed before it answers, so
there is nothing in flight by the time the drivers would be asked.

The WFS obligation subsumes what was a separate gap: the superblock's
`free_blocks` trailed the bitmaps because no path wrote it back. `wfs_sync_task`
is that path, and the clean unmount is its caller.
