## Device Manager and Bus Enumeration

> **Documentation status: Implemented reference.** The state machine, rule
> engine, scanners, and publication protocol describe the source. Device
> removal, record generations, record events and the record listing are proposed
> in [Device Lifecycle](43-device-lifecycle.md) (#250); the device manager answers their requests with
> `WASMOS_ERR_DEVMGR_UNSUPPORTED_QUERY` until then.

This document describes the device manager service: its startup phase state
machine, rule engine, PCI bus scanner, ACPI bus scanner, and IPC protocol for
device inventory.

**Sources**: `src/services/device_manager/device_manager.c`,
`src/services/device_manager/device_manager_rules.c`,
`src/services/pci_bus/pci_bus.c`, `src/services/pci_bus/msi_bindings.c`,
`src/services/acpi_bus/acpi_bus.c`,
`scripts/system/devmgr/rules/default.<arch>.rules`

---

### Overview

The device manager is the central coordinator for hardware discovery. It:

1. Loads rule files from the filesystem during startup.
2. Spawns always-on drivers declared in the rules.
3. Receives device records from bus scanners (PCI, ACPI).
4. Matches each device against rules and spawns the appropriate driver.
5. Handles block-device registrations, routing them to filesystem mounts.

---

### Startup Phase State Machine

```c
typedef enum {
    HW_PHASE_INIT,
    HW_PHASE_SPAWN,
    HW_PHASE_IDLE,
    HW_PHASE_FAILED,
} hw_phase_t;
```

```c
typedef enum {
    HW_SPAWN_NONE,
    HW_SPAWN_RULE_PATH,
    HW_SPAWN_PCI_BUS,
    HW_SPAWN_ACPI_BUS,
} hw_spawn_target_t;
```

Relevant timeout and poll constants:

```c
#define DM_SPAWN_TIMEOUT_MS    5000
#define DM_SPAWN_POLL_MAX      65536
#define DM_SPAWN_SYNC_POLL_MAX 0x7FFFFFFF
```

The manager begins in `HW_PHASE_INIT`, where `initialize` creates its endpoints
and event loops, registers `devmgr.inv` and `devmgr.query`, sends
`PROC_IPC_NOTIFY_READY`, and then loads the rule files and looks up the
bootstrap modules. READY precedes rule loading and enumeration: it says the
endpoints are live and is not a milestone.

In `HW_PHASE_SPAWN` each pass drains the inventory endpoint and takes one
target from `next_spawn_target()`, in this order:

1. `HW_SPAWN_PCI_BUS`: spawned synchronously; its inventory is consumed in the
   same pass (`consume_pci_inventory`).
2. `HW_SPAWN_ACPI_BUS`: spawned synchronously, but its records arrive later
   through the inventory drain. A failed spawn is logged and startup goes on.
3. `HW_SPAWN_RULE_PATH`: the next queued rule. Queued always-spawn rules come
   first, then PCI, ACPI, and block rules, one rule in flight at a time. A
   rule naming a filesystem type is a mount request to fs-manager; every other
   rule's target is spawned by path with `PROC_IPC_SPAWN_WATCHED`
   (`dm_spawn_armed_rule_driver`), never with a ready-gated `_SYNC` spawn:
   kernel init holds the process manager's single ready-gated slot while
   sysinit starts, which is when the system rules load. The child's READY
   retires the rule. A driver that misses its READY deadline is given up, not
   respawned, since it is still running: `DM_SPAWN_TIMEOUT_MS` (5 s), and
   `DM_BLOCK_FS_READY_TIMEOUT_MS` (45 s) for a block-filesystem driver, which
   mounts its volume first. An always-spawn rule given up that way, or whose
   package ends cleanly before READY, is marked given up and never queued
   again (`always_spawn_rule_t.given_up`). A block-filesystem driver given up
   at its deadline is killed (reason `KILLED`, `dm_stop_abandoned_driver`):
   a volume never has two filesystem backends, and a later rule for the same
   volume, such as the system rules' copy of the `/boot` rule, starts the
   only one.

The manager has no FAT-specific target. A FAT volume comes up through a rule:
every FAT volume through an `ENV{FSTYPE}="fat"` rule, whose mount request
fs-manager performs by starting its own fs-fat backend. The `/boot` volume's
initfs rule adds `ENV{RO}="1"`, so the request carries `ro=1` and the backend
starts read-only. `ENV{RO}="1"` needs `ENV{FSTYPE}`: fs-manager alone knows
which types have a read-only mode, so a line with `RUN+=` and the key is
refused.

The manager has no target for fs-manager or fs-init either: the supervisor
spawns both from their boot modules ahead of the device manager
([Drivers and Services](15-drivers-and-services.md), "Bootstrap Startup
Chain").

With no target left the phase is `HW_PHASE_IDLE`; an arriving device or a
loaded rule file that queues a rule returns it to `HW_PHASE_SPAWN`.
`HW_PHASE_FAILED` is entered when the reply endpoint or its handlers cannot be
set up, the startup arguments are invalid, or pci-bus cannot be spawned.

---

### Rule Engine

**Source**: `src/services/device_manager/device_manager_rules.c`

#### Rule Types

| Kind constant                | Value | Trigger condition                     |
|------------------------------|-------|---------------------------------------|
| `RULE_SPAWN_KIND_NONE`       | 0     | Unused slot                           |
| `RULE_SPAWN_KIND_ALWAYS`     | 1     | `SUBSYSTEM=="boot"` — always spawn    |
| `RULE_SPAWN_KIND_BLOCK_FS`   | 2     | `SUBSYSTEM=="block"`, `"partition"` or `"volume"` + its matchers and mount |
| `RULE_SPAWN_KIND_PCI_MATCH`  | 3     | `SUBSYSTEM=="pci"` + class, ID or location attributes |
| `RULE_SPAWN_KIND_ACPI_MATCH` | 4     | `SUBSYSTEM=="acpi"` + class/subclass, optional `ATTR{io}` (I/O base), `ATTR{hid}` (ACPI `_HID`) and `ATTR{console}` (`1`: the firmware's console device) |

Capacity per rule type:

```c
#define ALWAYS_SPAWN_RULE_CAP 8
#define BLOCK_FS_RULE_CAP     8
#define PCI_MATCH_RULE_CAP    32
#define ACPI_MATCH_RULE_CAP   32
```

Wildcard sentinel for numeric fields:

```c
#define MATCH_ANY_U8  0xFFu
#define MATCH_ANY_U16 0xFFFFu
```

#### Rule File Locations

Rules are loaded from two path roots: the initfs root during startup, and the
system root once `/wasmos` is mounted. The second load replaces every rule
table, so a bootstrap rule applies only until the system rules are in. The
system rules carry a copy of the `/boot` mount rule, which may not have run
by then; the copy stands down when `/boot` is mounted already:

```c
#define DEVMGR_RULES_INIT_ROOT "/init/devmgr/rules"
#define DEVMGR_RULES_SYSTEM_ROOT "/wasmos/system/devmgr/rules"
#define DEVMGR_RULE_FILE       "default.rules"
```

Text buffer capacity, per rule file:

```c
#define DEVMGR_RULE_TEXT_CAP 16384
```

#### Rule Syntax

Each line is a comma-separated list of `KEY=="value"` matches, `KEY="value"`
assignments and `KEY+="value"` actions. `#` begins a line comment. A `boot`,
`block`, `partition` or `volume` rule names exactly one target: `RUN+=`, a
module the device manager spawns, or `ENV{FSTYPE}`, a filesystem type it asks
fs-manager to mount at the `ENV{MOUNT}` the rule must then carry. A `pci` or
`acpi` rule names `RUN+=`. The full key list is in
[Drivers and Services](15-drivers-and-services.md), "Rule Syntax".

Example from `scripts/system/devmgr/rules/default.x86_64.rules` (excerpt):

```
SUBSYSTEM=="volume", ATTR{uuid}=="49d6938d", ENV{MOUNT}="/user", ENV{FSTYPE}="fat"
SUBSYSTEM=="pci",   ATTR{class}=="0x03", ATTR{subclass}=="0x00", ATTR{prog_if}=="0x00", RUN+="system/drivers/fbpci.wap"
SUBSYSTEM=="acpi",  ATTR{class}=="0x07", ATTR{subclass}=="0x00", ATTR{io}=="0x3F8", RUN+="system/drivers/uart16550.wap"
SUBSYSTEM=="acpi",  ATTR{class}=="0x09", ATTR{subclass}=="0x00", ENV{RESTART}="on-failure", RUN+="system/drivers/keyboard.wap"
SUBSYSTEM=="acpi",  ATTR{class}=="0x09", ATTR{subclass}=="0x02", ENV{RESTART}="on-failure", RUN+="system/drivers/mouse.wap"
SUBSYSTEM=="acpi",  ATTR{class}=="0x08", ATTR{subclass}=="0x03", ENV{RESTART}="on-failure", RUN+="system/drivers/rtc.wap"
SUBSYSTEM=="pci",   ATTR{vendor}=="0x1AF4", ATTR{device}=="0x1003", RUN+="system/drivers/virtio_serial.wap"
```

Numeric attributes are parsed as hexadecimal (`parse_u8_hex`, `parse_u16_hex`)
or decimal (`parse_u8_dec`) depending on the field.

---

### PCI Bus Scanner

**Source**: `src/services/pci_bus/pci_bus.c`

The PCI bus service performs a full BDF (Bus:Device:Function) scan:

- 256 buses × 32 devices × 8 functions, at most 65 536 probes. A slot whose
  function 0 is absent or not multifunction has no further function probed.
- Reads vendor and device ID, class, subclass and prog_if, the interrupt pin and
  line, all six BARs with their sizes, and the MSI and MSI-X capability offsets.
- Skips entries with `vendor == 0xFFFF` (no device).
- Publishes at most 64 functions (`PCI_MAX_PUBLISHED_DEVICES`) and logs when
  the table is full.
- Configures the interrupt line of a function that has an interrupt pin as
  level-triggered, active-low.

Each discovered function is published to the device manager's inventory
endpoint as a `wasmos_pci_device_desc_t` (`DEVMGR_PUBLISH_DEVICE_DESC`,
`arg0 = buffer_id, arg1 = offset, arg2 = size`), one slot per function in a
transfer buffer pci-bus owns and lends to device-manager for reading.

After the full scan, sends `DEVMGR_PCI_SCAN_DONE (0x901)` to signal completion.

The scanner locates the device manager's inventory endpoint by looking up the
service `"devmgr.inv"` with 1024 retries (to handle startup ordering races).

#### BAR Sizing and Address Decode

A BAR is sized by writing all-ones and reading back the mask, which needs the
function's decode of that space off for the duration (`pci_probe_bar_size`).
Decode is enabled per address space -- command bit 0 for I/O, bit 1 for memory
(PCI Local Bus 3.0 §6.2.2) -- so each probe turns off only the space it
measures. The one window that is never probed is a memory BAR backing the live
console: the kernel scans out of the UEFI GOP framebuffer, which is a memory
BAR of the display function, and with its decode off CPU writes to the
framebuffer are dropped, not delayed. `pci_bar_is_console` skips any memory
BAR whose base lies at or below the framebuffer within 256 MiB; such a BAR is
published with size 0.

After sizing, `pci_enable_decode` turns on the decode of every space the
function has a BAR for at an assigned (non-zero) address, and leaves decode
the firmware already enabled as it is. Firmware need not leave it on -- edk2
on aarch64 leaves memory decode off on functions it no longer drives -- and a
driver granted a window onto a BAR that does not decode reads all-ones. A BAR
at address 0 enables nothing: I/O decode at port 0 would claim legacy ports.

#### Resident Phase: Configuration-Space Owner

pci-bus does not exit after the scan. It registers the service name `"pci"`
**before** scanning — publishing devices is what makes device-manager spawn
drivers, and a driver must never find the bus service missing — and then serves
requests for the rest of the boot.

It stays resident because it is the only process that may write configuration
space (the `pci.config` capability; the kernel serialises access behind
`pci_config_read` / `pci_config_write` -- the 0xCF8/0xCFC port pair on x86_64,
ECAM located through the ACPI MCFG on aarch64, `pci_cfg_aarch64.c`): device-manager grants each
driver register windows covering that device's own BARs -- the `[[regions]]`
the driver declared, each `"bar"` region resolved to an I/O-port or a
memory-mapped window by the BAR's kind (`dm_resolve_declared_regions`) -- which
excludes config space. Widening that grant would give every driver read/write access to every
device on the bus.

device-manager learns what a rule's driver declares -- capability bits,
`[[regions]]`, DMA budget -- from the process manager: by boot-module index
(`PROC_IPC_MODULE_META_DESC`) for a driver in the boot image, and by path
(`PROC_IPC_MODULE_META_FILE`, read through fs-manager, answered deferred) for a
driver on a filesystem. A PCI rule is not armed until that answer is in, nor
while a freshly loaded rule set's metadata is still stale: armed earlier, its
driver would be spawned without the windows it declared. A driver that cannot
be described is spawned without declared windows, with the legacy BAR0-derived
I/O window. The address/data pair a driver carries is the architecture's: a
LAPIC message on x86_64, the GICv3 ITS doorbell with the slot as EventID, or
a GICv2m frame's MSI_SETSPI_NS with the slot's SPI, on aarch64 ([38-aarch64-platform.md](38-aarch64-platform.md)); pci-bus programs it
the same way. An MSI binding whose owner has died belongs to no one: the
kernel disabled the function's MSI and MSI-X at the owner's reap, and the next
driver to bind the function takes the binding over.

Requests are served on a **dedicated endpoint**, separate from the one used for
device-manager traffic: a reply-matching loop discards messages it did not ask
for, which is how a driver's request would otherwise vanish during a lookup.

| Opcode                | Value | Purpose |
|-----------------------|-------|---------|
| `PCI_IPC_MSI_QUERY`   | 0xd00 | `arg0 = bdf` → `arg0 = WASMOS_PCI_MSI_KIND_*`, `arg1 = vector count` |
| `PCI_IPC_MSI_BIND`    | 0xd01 | `arg0 = (bdf << 8) \| entry`, `arg1/arg2 = address`, `arg3 = data` |
| `PCI_IPC_MSI_UNBIND`  | 0xd02 | `arg0 = (bdf << 8) \| entry` |
| `PCI_IPC_BUS_MASTER_REQ` | 0xd03 | `arg0 = bdf` → bus mastering on, for a driver that takes no MSI |
| `PCI_IPC_INTX_ENABLE_REQ` | 0xd04 | `arg0 = bdf` → bus mastering on and `INTX_DISABLE` cleared, for a driver on its INTx fallback |
| `PCI_IPC_RESP`        | 0xd80 | success; `arg0`/`arg1` as above, `arg0 = entry` for BIND and UNBIND, 0 otherwise |
| `PCI_IPC_ERROR`       | 0xdff | `arg0 = 0`, `arg1` = packed `WASMOS_ERR_MSI_*` code |

`MSI_BIND` walks the capability list (`0x11` MSI-X, preferred; `0x05` MSI),
writes the address/data pair the caller obtained from `wasmos_msi_alloc` into the
device, then sets bus-mastering (a message write is DMA) and `INTX_DISABLE` (so
the device stops driving its shared wire). A function is claimed by the first
endpoint that binds it and refuses a different one afterwards, so a driver cannot
redirect another device's interrupts to itself. See
`docs/architecture/05-x86-cpu-architecture.md` §Message-Signalled Interrupts for
the full ownership split.

MSI-X is reported in preference to MSI because it addresses each vector
independently; plain MSI needs one naturally-aligned block of consecutive
vectors, which the kernel allocator does not hand out, so it is reported as
exactly one vector.

Staying resident is also the prerequisite for hot-plug: a rescan opcode over the
scan function is a small addition, but knowing *when* to rescan needs an ACPI
GPE/SCI path that does not exist yet.

---

### ACPI Bus Scanner

**Source**: `src/services/acpi_bus/` -- `acpi_bus.c` (the service: host
calls, the inventory exchange) and `acpi_enum.c` (enumeration behind a platform
interface, which the host unit tests drive with fake firmware memory and fake
hardware).

#### Table Navigation

uACPI finds the tables itself, starting from the RSDP the kernel reports
(`acpi_rsdp_info`): RSDT or XSDT, the FADT, the DSDT and every SSDT. Each table
is mapped with `phys_map`, which maps the firmware memory holding it into
acpi-bus's linear memory; the windows stay mapped for the life of the service.

acpi-bus also looks up the SPCR (Serial Port Console Redirection) table when
the firmware provides one: its Generic Address Structure names the console
UART's address space and base, which acpi-bus compares against each device's
register windows.

#### AML Namespace Evaluation

acpi-bus does not read device information out of the AML bytes; it runs the
AML. ACPI tables describe devices largely in code -- a `_CRS` that builds and
returns a resource buffer, an `_STA` that reads a chipset register to decide
whether a port exists -- so the answer to "which devices, at which resources"
exists only once those methods have executed. acpi-bus loads the DSDT and every
SSDT into an ACPI namespace and evaluates it with uACPI (`libs/uacpi`, MIT,
vendored unmodified, compiled to wasm32 into acpi-bus). Two compile-time
switches configure it (`src/services/acpi_bus/BUILD.py`):
`UACPI_REDUCED_HARDWARE` leaves out the event subsystem, which would install
the SCI as part of loading the namespace, and `UACPI_OVERRIDE_ATOMIC` takes the
atomic helpers from `uacpi_atomic.h`: plain accesses in place of uACPI's
read-modify-write atomics, exact because uACPI runs on acpi-bus's one thread.

Sequence, once per boot:

1. `uacpi_initialize`, then `uacpi_namespace_load` over the DSDT and every SSDT
   the RSDT/XSDT lists, then `uacpi_namespace_initialize`, which runs `_REG`
   and the `_INI` methods as the specification requires (ACPI 6.5 §6.5.1).
2. Every `Device` in the namespace, depth first: `_STA` (ACPI 6.5 §6.3.7; a
   device without one is present and functioning). A device that is neither
   present nor functioning is not published and its children are not visited;
   one that is functioning but not present is not published, its children are.
3. Identification: `_HID`, then each `_CID`, against the device table below;
   the first match decides the class. A device none of them matches is logged
   once per id and not published.
4. Resources: `_CRS`, decoded into resources (ACPI 6.5 §6.4). Every I/O Port,
   Fixed I/O Port and 32-bit (Fixed) Memory Range becomes a register window, in
   resource order, and the first IRQ or Extended Interrupt is the device's
   interrupt (an ISA line, or a GIC GSIV on aarch64). A device that lists no
   window of its own (the PS/2 mouse behind the i8042) takes the table's
   default I/O window.

A device whose `_STA`, identification or `_CRS` evaluation fails is logged with
its namespace path and uACPI status and is not published. There is no fallback
to reading bytes: a resource set acpi-bus did not obtain by evaluation is a
resource set it does not know.

The namespace is evaluated, not enabled: acpi-bus does not switch the machine
into ACPI mode, install the SCI, or arm GPEs, fixed events or sleep states.
TODO: SCI, GPE and Notify handling, which power buttons, hotplug and thermal
events need; it means building uACPI without `UACPI_REDUCED_HARDWARE` and
routing the SCI to acpi-bus with `irq.route`.

#### Platform Callbacks and Operation Regions

uACPI reaches the machine only through the `uacpi_kernel_*` callbacks, which
acpi-bus implements over host calls; none is an IPC request, so evaluation
never waits on another process.

| uACPI needs | acpi-bus provides it with |
|-------------|---------------------------|
| the RSDP | `acpi_rsdp_info` |
| `map` / `unmap` of firmware memory | `phys_map`; mappings last for the life of the service and `unmap` is empty |
| port I/O (`io_map`, `io_read*`, `io_write*`) | `io_in*` / `io_out*`, under `acpi.opregion` |
| PCI configuration (`pci_device_open`, `pci_read*`, `pci_write*`) | `pci_config_read` / `pci_config_write_width`, under `pci.config` |
| time (`get_nanoseconds_since_boot`, `stall`, `sleep`) | the scheduler tick (`sched_ticks`, 4 ms resolution); `io_wait` per microsecond, or a sleep where there is no port 0x80 (aarch64); `sched_sleep_ms`, which is never short of the time asked |
| allocation, logging | the service heap, `printf` |
| locks, semaphores, thread id, interrupt masking | trivial implementations: uACPI runs on acpi-bus's one thread; a semaphore wait that finds no unit fails rather than blocks, since nothing else could signal it |
| work items (Notify dispatch) | queued, and run after namespace initialisation and after the walk, never inside the AML that scheduled them |

Operation regions follow from the table. A SystemMemory region is mapped with
`phys_map` and accessed in place, which reaches firmware ACPI memory only; a
region over device memory fails its access (TODO: a SystemMemory region over
MMIO, which chipset registers on real boards use, needs a device-memory
mapping). A SystemIO region is accessed port by port;
the kernel decides each access against the `acpi.opregion` deny-list
([Capability and Policy](10-capability-and-policy.md)), so AML cannot reach the
PCI configuration mechanism, the interrupt and timer hardware, or a port a
running driver has been granted. A PCI_Config region resolves its function from
the device's `_ADR` and its root bus's `_SEG`/`_BBN`. `pci_config_read` moves
whole dwords, and a narrower read is sliced out of the enclosing dword; every
write goes out as one access of its own width (`pci_config_write_width`),
never as a rewrite of the enclosing dword, which
would replay its other bytes and clear any write-one-to-clear bit among them.
Regions in any other space (EmbeddedControl, SMBus, GeneralPurposeIO, ...) have
no handler, and a method that touches one fails.

The interpreter state lives in acpi-bus's heap, which bounds the namespace a
firmware can describe; a namespace that does not fit fails initialisation and
publishes no device.

#### Device Table

A recognised `_HID` or `_CID` maps onto the PCI class a rule matches:

| `_HID`   | Device                    | Class | Subclass | prog_if |
|----------|---------------------------|-------|----------|---------|
| PNP0501  | 16550A serial             | 0x07  | 0x00     | 0x02    |
| ARMH0011 | Arm PL011 UART            | 0x07  | 0x00     | 0x80    |
| PNP0303  | AT keyboard (i8042)       | 0x09  | 0x00     | 0x00    |
| PNP0F03  | MS serial mouse           | 0x09  | 0x02     | 0x00    |
| PNP0F13  | PS/2 mouse (i8042)        | 0x09  | 0x02     | 0x00    |
| PNP0700  | Floppy controller         | 0x01  | 0x02     | 0x00    |
| PNP0400  | Parallel port ECP         | 0x07  | 0x01     | 0x00    |
| PNP0401  | Parallel port EPP         | 0x07  | 0x01     | 0x01    |
| PNP0B00  | CMOS RTC                  | 0x08  | 0x03     | 0x00    |
| PNP0C04  | FPU/coprocessor           | 0x0B  | 0x80     | 0x00    |
| PNP0C02  | Motherboard resources     | 0x08  | 0x80     | 0x00    |
| QEMU0002 | QEMU fw_cfg               | 0x08  | 0x80     | 0x01    |

acpi-bus also publishes one device from its board table: `PL031`, the Arm RTC
(class 0x08, subclass 0x03, prog_if 0x00, MMIO 0x09010000 length 0x1000, INTID
34), when the DSDT carries QEMU's OEM ID and a GTDT is present. The default I/O
window is that of PNP0F03 and PNP0F13: 0x60, 8 ports. A recognized device with
no window at all is not published, and at most 32 devices are.


#### Publication

Each recognised device is published as a `wasmos_acpi_device_desc_t`
(`DEVMGR_PUBLISH_ACPI_DEVICE_DESC`, `arg0 = buffer_id, arg1 = offset, arg2 =
size`): the `_HID`, the class triple, up to four register windows as region
grants, the interrupt identifier, and `WASMOS_ACPI_DEVICE_CONSOLE` when one of
its windows is the SPCR console's. acpi-bus owns the descriptor buffer and lends
it to device-manager for reading, one slot per device; it therefore stays
resident after `DEVMGR_ACPI_SCAN_DONE (0x905)`, because its exit would destroy
the buffer while device-manager may still be reading descriptors from it.

The scan is off the boot path. acpi-bus signals ready once it is started,
before it evaluates anything, and device-manager's bring-up goes on to storage
without waiting for the scan: the storage drivers are PCI devices, and AML
evaluation takes as long as the firmware's methods and the machine make it.
The records and `DEVMGR_ACPI_SCAN_DONE` arrive through the inventory drain,
which runs on every pass of the bring-up and the idle loop alike, so the
endpoint's queue never fills behind bring-up; each record is matched against
the ACPI rules as it arrives (and again when the rules load). Because the AML
now runs alongside live storage drivers, a SystemIO region over a port one of
them holds is refused by the `acpi.opregion` deny-list, and the method that
reads it fails ([Capability and Policy](10-capability-and-policy.md)).

The descriptor (version 2) also carries the device's absolute namespace path,
or `board:<HID>@<MMIO base>` for a board device, which has no namespace node:
the identity its record will be keyed by ([Device
Lifecycle](43-device-lifecycle.md)). acpi-bus does not publish a device whose
path is unknown or does not fit.

Device-manager records an ACPI device with `bus = 0xFF`, its windows in
`bars[]` and its first I/O window's base in `io_port_base` (what `ATTR{io}`
matches). An ACPI-matched driver is granted those windows as region grants in
the same order (an MMIO window rounded out to whole pages) and the interrupt,
and is spawned with `hid=`, `io=` or `mmio=` and `irq=`. The firmware describes
the windows; the driver's own module descriptor contributes only DMA: a driver
whose manifest declares `dma.buffer` with a page budget is also granted
`DEVMGR_CAP_DMA` and that budget (`dm_acpi_caps`). An ACPI rule's descriptor is
always fetched with the deferred `PROC_IPC_MODULE_META_FILE` request, and the
rule waits for the answer before it is armed, as a PCI rule does. When the firmware
names a console (an SPCR exists, `WASMOS_ACPI_DEVICE_CONSOLE_KNOWN`), every
ACPI device is also told whether it is that console (`console=1` or
`console=0`); without an SPCR no `console=` is passed and a driver keeps its
own default (COM1 for the 16550 backend). A rule binds the firmware's choice
with `ATTR{console}=="1"`, and a device that several ACPI rules select gets one
driver (`dm_acpi_device_driven`).

### IPC Opcode Summary

| Opcode                        | Value | Direction            | Meaning                      |
|-------------------------------|-------|----------------------|------------------------------|
| `DEVMGR_PCI_SCAN_DONE`        | 0x901 | pci_bus → devmgr     | PCI scan complete            |
| `DEVMGR_QUERY_MOUNT_REQ`      | 0x902 | any → devmgr.query   | Query one mount record       |
| `DEVMGR_PUBLISH_BLOCK_DEVICE` | 0x903 | driver → devmgr      | Register a block device      |
| `DEVMGR_ACPI_SCAN_DONE`       | 0x905 | acpi_bus → devmgr    | ACPI/AML scan complete       |
| `DEVMGR_PUBLISH_DEVICE_DESC`  | 0x906 | pci_bus → devmgr     | One PCI function (descriptor) |
| `DEVMGR_PUBLISH_VOLUME`       | 0x907 | volume-manager → devmgr | Register a volume         |
| `DEVMGR_UNPUBLISH_BLOCK_DEVICE` | 0x908 | publisher → devmgr | Retire a block device by canonical id |
| `DEVMGR_UNPUBLISH_VOLUME`     | 0x909 | publisher → devmgr   | Retire a volume by canonical id |
| `DEVMGR_PUBLISH_ACPI_DEVICE_DESC` | 0x90A | acpi_bus → devmgr | One ACPI device (descriptor) |
| `DEVMGR_UNPUBLISH_DEVICE_DESC` | 0x90B | publisher → devmgr | Remove one record (doc 43, "Publication and Removal") |
| `DEVMGR_SUBSCRIBE_REQ` / `DEVMGR_UNSUBSCRIBE_REQ` | 0x90C / 0x90D | any → devmgr.query | Record events (proposed, doc 43) |
| `DEVMGR_LIST_RECORDS_REQ` | 0x90E | any → devmgr.query | List the live records (proposed, doc 43) |
| `DEVMGR_MOUNT_INFO`           | 0x980 | devmgr → requester   | Mount record found           |
| `DEVMGR_QUERY_DONE`           | 0x981 | devmgr → requester   | No mount record at that index |
| `DEVMGR_UNPUBLISH_RESP`       | 0x982 | devmgr → requester   | Retirement answer: `arg0` = 0 or a packed code |
| `DEVMGR_EVENT_NOTIFY` | 0x983 | devmgr → subscriber | One record event (proposed, doc 43) |
| `DEVMGR_IPC_RESP`             | 0x984 | devmgr → requester   | Answer to 0x90C-0x90E (proposed, doc 43) |
| `DEVMGR_IPC_ERROR`            | 0x9FF | devmgr → requester   | Refusal of 0x90C-0x90E: `arg0` = packed code |

Retired values: `0x900` (`DEVMGR_PUBLISH_DEVICE`, the packed four-word form) and
`0x904` (`DEVMGR_QUERY_BLOCK_MOUNT_REQ`).

---

### Event Loop Architecture

The device manager maintains independent event loops, each on its own IPC
endpoint:

| Loop variable          | Endpoint purpose                                         |
|------------------------|----------------------------------------------------------|
| `g_dm_ipc_loop`        | Main IPC endpoint — commands from other services         |
| `g_dm_inventory_loop`  | Inventory endpoint — device records from bus scanners    |
| `g_dm_query_loop`      | Query endpoint — device info requests                    |
| `g_dm_rules_loop`      | Rules endpoint — file reads from the filesystem manager  |
| `g_dm_mount_loop`      | Mount endpoint — answers to the mount requests sent to fs-manager |
| `g_dm_sv_loop`         | Supervisor endpoint — name watch on `supervisor` and submission answers |
| `g_dm_spawn_loop`      | Spawn endpoint — replies and child events of watched driver spawns |
| `g_sysfs_loop`         | sysfs owner endpoint — renders of `/sys/devices` (`device_manager_sysfs.c`) |

Each loop polls its own endpoint and dispatches to its own handler set. This
lets the device manager interleave rule loading with device arrival events
without blocking either path.

The sysfs owner endpoint is in every select set the device manager parks on
-- IDLE, the synchronous call, and the inventory, rules and mount loops' -- so
any park wakes for a render; the synchronous call serves it in place, and the
other waits return to the main loop, which serves it at its top. A read of `/sys/devices` can be what a blocking request
of the device manager's is waiting on -- fs-manager routes it to sysfs, which
asks the device manager to render it -- so a render is answered wherever the
device manager waits ([sysfs](40-sysfs.md), "Never Blocking"). It registers
`devices/pci`, `devices/acpi`, `devices/block` and `devices/volume` with one
directory per record, again whenever a sysfs appears, registers a record when
it is published and unregisters a block device or volume when it is retired.

---

### Structural Invariants

1. **Bus scanners run before the rules that need them.** pci-bus and acpi-bus
   are spawned from their boot modules ahead of every rule spawn. The PCI
   inventory is consumed before the first rule runs; ACPI records are matched
   as they arrive.

2. **An ACPI device is recorded with the bus sentinel 0xFF.** The device
   manager sets `bus = 0xFF` in the record it makes of an ACPI descriptor, so
   the rule matcher tells ACPI devices from PCI devices.

3. **Rule matching uses `MATCH_ANY_U8 / MATCH_ANY_U16` wildcards.** A rule
   that omits `vendor` or `device` matches any value via the wildcard
   sentinel rather than an explicit wildcard string.

4. **Block devices and volumes trigger mount routing.** When a
   `DEVMGR_PUBLISH_BLOCK_DEVICE` or `DEVMGR_PUBLISH_VOLUME` arrives, the device
   manager checks the block rule table. A matching rule with `ENV{FSTYPE}`
   becomes a mount request to fs-manager, which starts and owns the filesystem
   driver; one with `RUN+=` (the bootstrap rule for `/boot`) spawns the
   filesystem driver directly with the declared mount point.

5. **The inventory endpoint is separate from the command endpoint.** Bus
   scanners use `"devmgr.inv"` (not `"devmgr"`), so high-volume inventory
   floods cannot starve other service command traffic.

   **Only entitled senders publish.** `devmgr.inv` is discoverable by name, so
   every record is checked against its sender (`ipc_endpoint_has_cap` on the
   message's source): PCI and ACPI device records and `DEVMGR_*_SCAN_DONE`
   need `inventory.device`, block-device and volume records -- published or
   retired -- need `inventory.storage`. A refused publication is dropped and
   logged ("refused inventory message ... without <capability>"); a refused
   retirement is answered with `WASMOS_ERR_DEVMGR_NOT_PUBLISHER`. Mount queries
   (`DEVMGR_QUERY_MOUNT_REQ`) stay open.

6. **Rule tables are bounded and say so.** The PCI and ACPI rule tables hold
   32 rules each (always-spawn and block rules, 8). A rule set larger than its
   table loads up to the table, and the device manager logs how many rules were
   left out ("<n> pci rule(s) did not fit the rule table") rather than dropping
   them unseen. Several rules may match one device; each spawns its driver.

7. **A spawned driver's first outcome decides the rule for that device.**
   READY retires the rule for the device. An exit with a failure status before
   READY is a failed spawn and is retried, up to 8 times, after which the device
   is given up on ("gave up on <path>"). An exit with status 0 before READY
   means the driver looked and found nothing to drive -- the ramfb driver on a
   machine with fw_cfg but no ramfb -- so the device is retired at once
   ("<path> declined the device") instead of retried. A driver's entry that
   returns ends the process with what it returned (doc 09, "Exit Status and
   Exit Reason"), so only a driver that deliberately returns 0 declines; one
   whose bring-up failed returns its packed code and is retried. A driver that ends after
   READY is not the device manager's to restart; a supervised unit
   (`ENV{RESTART}`) is.
