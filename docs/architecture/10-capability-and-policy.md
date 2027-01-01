## Capability and Policy System

> **Documentation status: Implemented reference.** Everything here ships, except
> the tie of `pci.config` writes to function ownership, marked TODO(#489) below.

This document describes the kernel capability model: the capability kinds,
per-context storage, the spawn profile and who may request one, capability
enforcement at each action site, and the IRQ-route policy table.

**Sources**: `src/kernel/capability.c`, `src/kernel/policy.c`,
`src/kernel/include/capability.h`, `src/kernel/include/policy.h`

---

### Overview

Capabilities are per-context boolean grants tracked in a kernel-side list.
A process cannot use a hardware resource (I/O ports, MMIO, IRQ lines, DMA
buffers, system-control operations) unless the kernel has granted it the
corresponding capability. Capability checks are enforced at the hostcall
layer before any hardware access occurs.

There are two levels of capability:

1. **Presence check** — `capability_has(context_id, kind)`: does the context
   hold the capability at all?
2. **Spawn profile** — per-context constraints optionally applied after the
   presence check: register windows, the interrupts the context may route,
   DMA direction, DMA byte limit, and DMA physical windows.

The kernel context (id 0) is given all capabilities at `capability_init()`.
All other contexts start with no capabilities.

---

### Capability Kinds

```c
typedef enum {
    CAP_IO_PORT           = 0,   // mask bit 0: access x86 I/O ports
    CAP_IRQ_ROUTE         = 1,   // mask bit 1: route hardware IRQ lines to an endpoint
    CAP_MMIO_MAP          = 2,   // mask bit 2: map MMIO physical regions
    CAP_DMA_BUFFER        = 3,   // mask bit 3: map borrows for DMA, allocate DMA regions
    CAP_SYSTEM_CONTROL    = 4,   // mask bit 4: system halt, reboot, power-off
    CAP_SUBSYSTEM_REGISTER= 5,   // mask bit 5: register broker subsystems + exec-format handlers
    CAP_SVC_CLASS_REGISTER= 6,   // mask bit 6: register a service under a virtual class
    CAP_CONSOLE_OWNER     = 7,   // mask bit 7: register the console ring
    CAP_SPAWN_GRANT       = 8,   // mask bit 8: put hardware grants on a spawned child
    CAP_SVC_CONTROL       = 9,   // mask bit 9: submit, kill, declare the boot set (supervisor)
    CAP_PCI_CONFIG        = 10,  // mask bit 10: PCI config space (pci_config_read/write)
    CAP_RTC_EFI           = 11,  // mask bit 11: the UEFI clock (rtc_efi_get/rtc_efi_set)
    CAP_INVENTORY_DEVICE  = 12,  // mask bit 12: publish PCI/ACPI records to device-manager
    CAP_INVENTORY_STORAGE = 13,  // mask bit 13: publish/retire block and volume records
    CAP_KEYRING_REGISTER  = 14,  // mask bit 14: register a trusted package-signing key
    CAP_KEYRING_ADMIN     = 15,  // mask bit 15: change what the keyring trusts
    CAP_FS_INSPECT        = 16,  // mask bit 16: list other processes' open files
    CAP_ACPI_OPREGION     = 17,  // mask bit 17: AML SystemIO ports outside the deny-list
    CAP_APPS_INSTALL      = 18,  // mask bit 18: install/remove packages in /user/apps
    CAP_SYSFS_REGISTER    = 19,  // mask bit 19: register nodes in /sys with sysfs
    CAP_KEYMAP_SET        = 20,  // mask bit 20: change the vt's keyboard layout
} capability_kind_t;

#define CAPABILITY_KIND_COUNT 21u
#define CAP_ALL_MASK  ((1u << CAPABILITY_KIND_COUNT) - 1u)   // every kind
#define CAPABILITY_DMA_WINDOW_LIMIT 16u
```

Capability names used in `linker.metadata` capability declarations map to
these kinds via `capability_grant_name`:

| Metadata name          | Kind granted             |
|------------------------|--------------------------|
| `"io.port"`            | `CAP_IO_PORT`            |
| `"irq.route"`          | `CAP_IRQ_ROUTE`          |
| `"mmio.map"`           | `CAP_MMIO_MAP`           |
| `"dma.buffer"`         | `CAP_DMA_BUFFER`         |
| `"system.control"`     | `CAP_SYSTEM_CONTROL`     |
| `"subsystem.register"` | `CAP_SUBSYSTEM_REGISTER` |
| `"svc.class"`          | `CAP_SVC_CLASS_REGISTER` |
| `"console.owner"`      | `CAP_CONSOLE_OWNER`      |
| `"spawn.grant"`        | `CAP_SPAWN_GRANT`        |
| `"svc.control"`        | `CAP_SVC_CONTROL`        |
| `"pci.config"`         | `CAP_PCI_CONFIG`         |
| `"rtc.efi"`            | `CAP_RTC_EFI`            |
| `"inventory.device"`   | `CAP_INVENTORY_DEVICE`   |
| `"inventory.storage"`  | `CAP_INVENTORY_STORAGE`  |
| `"keyring.register"`   | `CAP_KEYRING_REGISTER`   |
| `"keyring.admin"`      | `CAP_KEYRING_ADMIN`      |
| `"fs.inspect"`         | `CAP_FS_INSPECT`         |
| `"acpi.opregion"`      | `CAP_ACPI_OPREGION`      |
| `"apps.install"`       | `CAP_APPS_INSTALL`       |
| `"sysfs.register"`     | `CAP_SYSFS_REGISTER`     |
| `"keymap.set"`         | `CAP_KEYMAP_SET`         |

The kind values are ABI: `abi/constants.yaml` publishes them as `WASMOS_CAP_*`,
and `capability.h` asserts that the enum matches. Any unrecognized name returns
-1 and grants nothing. `CAP_SVC_CLASS_REGISTER`
gates registering a service under a virtual class (class-based discovery,
[Process and IPC](09-process-and-ipc.md)); the plain name registration path is
ungated. `CAP_CONSOLE_OWNER` gates `klog_register_ring`: the console ring
receives every tty's output and the kernel log, and its registrant owns the console UART (COM1 on x86_64, the PL011 on aarch64)
([Virtual Terminal](19-virtual-terminal.md)); only the vt declares it.

`CAP_SPAWN_GRANT` and `CAP_SVC_CONTROL` gate requests rather than hardware;
see "Requester Checks" below. `CAP_PCI_CONFIG` gates the
`pci_config_read` / `pci_config_write` / `pci_config_write_width` host calls;
pci-bus declares it, and
acpi-bus, whose AML evaluation reads and writes PCI_Config operation regions
([Device Manager](16-device-manager-and-bus-enumeration.md)).
Without it, a process may still READ the config space of the one function it
owns -- the one its spawn profile names, until its reap retires it -- which is
how a virtio-modern driver finds its register blocks; writing needs
`pci.config` (`pci_config_guest_read`, `src/kernel/pci_config.c`).
`CAP_RTC_EFI` gates the `rtc_efi_get` / `rtc_efi_set` host calls, which run
the firmware's GetTime and SetTime (`src/kernel/efi_rtc.c`); only the rtc_efi
driver declares it. It is its own kind, not `system.control`, so the clock
driver cannot also halt or reboot the machine.
`CAP_INVENTORY_DEVICE` and `CAP_INVENTORY_STORAGE` gate what device-manager
accepts on its inventory endpoint (`devmgr.inv`), which it checks with
`ipc_endpoint_has_cap` on each record's sender: PCI and ACPI device records and
the end of a bus scan need `inventory.device` (pci-bus, acpi-bus); block-device
and volume records, published or retired, need `inventory.storage` (ata,
virtio-blk, the partition manager, the volume manager). The inventory decides
which drivers device-manager spawns and what it grants them, so a record from
anyone else would be a request for hardware
([Device Manager](16-device-manager-and-bus-enumeration.md)).
`CAP_APPS_INSTALL` gates what the app registry changes in its install
directory, `/user/apps`: it checks `ipc_endpoint_has_cap` on the sender of each
`APPREG_IPC_INSTALL_REQ` and `APPREG_IPC_REMOVE_REQ` when it arrives
([CLI and User Space](23-cli-and-user-space.md), "App Registry"). The `pkg`
utility declares it; listing needs nothing.

`CAP_SYSFS_REGISTER` says a service may register nodes in `/sys` at all: sysfs
checks `ipc_endpoint_has_cap` on the sender of each `SYSFS_REGISTER_REQ`. WHERE
it may register is sysfs's own entitlement table, which maps each subtree to
the service that owns it ([sysfs](40-sysfs.md), "Entitlement"). The services
that own a subtree declare it.

`CAP_KEYMAP_SET` gates changing the keyboard layout every console and
graphical session types with: the vt checks `ipc_endpoint_has_cap` on the
sender of each `VT_IPC_SET_KEYMAP_REQ` when it arrives and answers one without
it `vt.KEYMAP_NOT_AUTHORIZED` ([Virtual Terminal](19-virtual-terminal.md),
"Switching the layout"). The `keymap` utility declares it; showing and listing
layouts need nothing. It gates only the live switch: the boot configuration
`keymap set --save` writes (`VT_KEYMAP_CONFIG_PATH`) is protected by nothing
but the write permissions of the volume it is on, `/wasmos` (doc 42).

`CAP_ACPI_OPREGION` gates the port I/O of AML SystemIO operation regions:
firmware AML reads and writes whatever ports its `OperationRegion`s declare,
including bases it computes at run time, so no range granted ahead of
evaluation can cover it. Its holder may use `io_in*` / `io_out*` on any port
except the deny-list, which the kernel evaluates on every access:

- `0xCF8`-`0xCFF`, the PCI configuration mechanism; configuration access goes
  through `pci_config_read` / `pci_config_write` / `pci_config_write_width`,
  which serialise it;
- `0x20`-`0x21` and `0xA0`-`0xA1` (the 8259 PICs), `0x40`-`0x43` (the PIT),
  `0x4D0`-`0x4D1` (the ELCR): interrupt and timer hardware the kernel drives;
- every port inside an I/O region currently granted to another process, so AML
  cannot reach behind a running driver.

A denied access fails with `WASMOS_ERR_IO_NOT_AUTHORIZED`, which uACPI reports
as a failed operation region access and which fails the method that made it.
Only acpi-bus declares the capability. It is its own kind, not `io.port`,
because `io.port` authorises exactly the windows device-manager granted.

---

### Per-Context State

```c
typedef struct {
    uint32_t context_id;
    uint8_t  configured;               // 1 once any capability has been granted
    uint8_t  spawn_profile_configured; // 1 once capability_set_spawn_profile called
    uint32_t region_count;
    capability_region_t regions[CAPABILITY_REGION_LIMIT]; // register windows, by region index
    uint32_t irq_count;
    uint32_t irqs[WASMOS_IRQ_GRANT_LIMIT]; // interrupt identifiers the context may route
    uint32_t dma_direction_flags;      // WASMOS_DMA_DIR_* bitmask
    uint32_t dma_max_bytes;            // largest single mapping, and region budget
    uint64_t dma_pinned_bytes;         // region bytes charged against dma_max_bytes
    uint32_t dma_window_count;
    wasmos_dma_window_t dma_windows[CAPABILITY_DMA_WINDOW_LIMIT];
    uint32_t mask;                     // active capability bits
} capability_context_state_t;

typedef struct {
    uint32_t kind;   // WASMOS_REGION_GRANT_*
    uint32_t length; // ports (IO) or bytes (MMIO), never 0
    uint64_t base;   // first port (IO) or physical address (MMIO)
    uint64_t kva;    // MMIO: kernel VA of `base`; IO: 0
} capability_region_t;
```

These records are stored in `g_cap_ctx`, a list backed by the array-chunk
allocator (`LIST_IMPL_ARRAY_CHUNK`, initial capacity 16). `capability_init()`
pre-allocates the kernel context record (id 0) with `mask = CAP_ALL_MASK`.

Lookup is a linear scan; context IDs are assigned once at spawn and are
stable for the lifetime of the process. `g_cap_lock` guards the records; readers
work on a copy (`capability_snapshot`). `capability_release_context` drops a
record when its process is reaped.

---

### Granting Capabilities

`capability_grant_name(context_id, name, name_len, flags)`:
- Called from the process manager during spawn, after reading the app manifest.
- Maps the name string to a mask bit.
- ORs the bit into `ctx->mask` and sets `ctx->configured = 1`.
- For `dma.buffer`, `flags` is the budget in 4 KiB pages. If no window is declared
  yet, the grant opens one window, [0, 2 GiB), in both directions, and sets the
  budget. A package that declares `dma.buffer` more than once therefore gets the
  first record's budget; the process manager reports the same one
  (`wasmos_module_meta_desc_t.dma_budget_pages`, `wasmos_app_dma_budget_pages`),
  so the spawn profile the device manager builds from it agrees. Other names
  ignore `flags`.
- Fails (returns -1) for unknown capability names.

`capability_set_spawn_profile(context_id, cap_flags, region_count, regions, irq_count, irqs, dma_direction_flags, dma_max_bytes, dma_window_count, dma_windows)`:
- Called during spawn when the requester supplies a capability descriptor
  (`wasmos_spawn_caps_v2_t`, the only form a spawn grants hardware access
  with).
- `irqs` lists interrupt identifiers: the architecture's own name for an
  interrupt, the value the `irq_route_ipc`/`irq_ack`/`irq_unroute`/
  `irq_configure` host calls take as `irq_line` -- an ISA line (0..15) on
  x86_64, a GIC SPI INTID (32..1019) on aarch64. At most
  `WASMOS_IRQ_GRANT_LIMIT` (4), and only with bit 2 (`irq`); a list without
  the bit refuses the profile, like a region without the bit of its kind.
- Stores fine-grained constraints for later per-operation enforcement.
- `cap_flags` is a `DEVMGR_CAP_*` mask.
- `regions` are the register windows, in region-index order (see Register
  Windows below). Each needs the bit of its kind: bit 0 (`io.port`) for an I/O
  window, bit 1 (`mmio.map`) for a memory-mapped one.
- `cap_flags` bit 2: the profile carries an interrupt list.
- `cap_flags` bit 3: the profile carries DMA directions, budget, and windows. With
  the bit clear, the manifest's DMA grant stays as it is.
- `cap_flags` bit 4: the profile names a PCI function (see Device Quiesce); the
  process manager handles it, not this call.
- If DMA is enabled, `dma_window_count` must be `> 0` and `≤
  CAPABILITY_DMA_WINDOW_LIMIT`; the window array is copied in full.
- Over-declared or malformed input is refused whole, never truncated.

### Register Windows

A driver addresses its device's registers as `(region, offset)` through the
`io_region_in*/out*` host calls and never names an absolute port or physical
address. `region` is an index into the profile's windows in the order the
driver declared them (`[[regions]]`, doc 13), so a window's position IS its
identity: a profile is never reordered or shortened, and a window the kernel
cannot honour exactly refuses the whole spawn rather than being dropped, since
dropping one would renumber every window after it.

A window (`wasmos_region_grant_t`) is one of two kinds:

| Kind                       | `base`            | `length` | Access                         |
|----------------------------|-------------------|----------|--------------------------------|
| `WASMOS_REGION_GRANT_IO`   | first I/O port    | ports    | one `in`/`out` of the width    |
| `WASMOS_REGION_GRANT_MMIO` | physical address  | bytes    | one load/store of the width    |

A memory-mapped window is page-aligned and outside system RAM. The process
manager maps it into the kernel (`device_window_map`, doc 06) before it
installs the profile, and the host call reaches the register through that
mapping, uncached; the driver holds no mapping of its own. An access to a
memory-mapped window must be naturally aligned (`WASMOS_ERR_IO_MISALIGNED`).

I/O ports are an x86 notion. Neutral kernel code reaches them only through
`arch/arch_io.h`; on an architecture without a port space every port access --
an I/O window, and the raw `io_in*` / `io_out*` / `io_wait` host calls -- is
refused with `WASMOS_ERR_IO_NO_PORT_SPACE`, so a driver there is given
memory-mapped windows only.

`capability_region_resolve` is the single resolution point: it bounds-checks
the WHOLE access against the window and answers the port or kernel VA, or a
packed `WASMOS_ERR_IO_*` code naming the refusal (no windows, no such region,
out of window, misaligned).

---

### Requester Checks

A spawn profile is authority the *requester* chooses: the manifest grants a
kind, the profile picks the I/O windows, IRQ lines and DMA windows -- including
DMA windows over arbitrary physical memory. So who may request one is checked:

- **Process manager.** Every spawn that carries a profile
  (`PROC_IPC_SPAWN_CAPS_V2`, and `PROC_IPC_SPAWN_WATCHED` with a capability
  descriptor; the packed forms that carried a grant in argument words are
  retired) asks `pm_caps_grant_allowed` before the child is created. A profile with any
  `cap_flags` bit set requires the requester to hold `spawn.grant`; otherwise
  the request is refused with `GRANT_NOT_AUTHORIZED` (`proc_pm`, or
  `proc_spawn` for a watched spawn) and nothing is spawned. A profile with no
  bits set only narrows the child and is open to everyone. Holders:
  device-manager and the supervisor.
- **Supervisor.** Submitting, killing, retracting, stopping and starting a unit
  and declaring the boot set require `svc.control` (`WASMOS_ERR_SUPERVISOR_NOT_AUTHORIZED`); listing is
  open. A submission carrying a capability descriptor also requires
  `spawn.grant` (`WASMOS_ERR_SUPERVISOR_GRANT_NOT_AUTHORIZED`): the supervisor
  spawns the unit under its own name, so it relays grants only from a submitter
  the process manager would accept them from directly. Holders of
  `svc.control`: the shell, the vt, the terminal, the workbench, sysinit,
  device-manager, fs-manager, and the `svc` and `apps` utilities.

A user-space server learns what a sender holds with the
`ipc_endpoint_has_cap(endpoint, cap)` host call, asked about the request's
source endpoint: the transport refuses a source the sender does not own, so its
owner is the sender. The answer is about the owner when asked; a sender that
has exited answers `WASMOS_NOENT`.

### Signed Packages

A capability is held because the module's manifest declares it, and the
requester checks above keep a process from exercising an authority it does not
hold. Two rules keep a process from acquiring one through an image instead
(`capability_manifest_grant_check`, applied to every manifest capability but
`ipc.basic` -- through `capability_manifest_name_check`, which also refuses a
name that is no capability -- when the process manager admits a spawn, before
any child exists, and again when the child starts and is granted them):

1. **What the signing key may grant.** `/boot`, `/user` and `/wfs` are
   writable, so a manifest alone proves nothing: any process could write a
   `.wap` declaring `spawn.grant` and spawn it. Every package the build packs
   ends in a signature record naming its key
   ([Runtime and Packaging](13-runtime-and-packaging.md), "Signature"), and
   `wasmos_app_trust` decides the package's trust level:

   | Signed by | Trust | Starts | Capabilities | AOT code |
   |---|---|---|---|---|
   | the build's system key, compiled into the kernel | system | yes | all its manifest declares | yes |
   | a publisher's key (the build's app key, or a keyring key) | publisher | yes | `ipc.basic` and the app kinds | yes |
   | nothing | unsigned | yes | `ipc.basic` | no |
   | a key no trusted key matches, or an altered package | invalid | **refused** | -- | -- |

   "Starts: yes" holds for a package that declares only what its trust allows:
   one declaring a capability beyond it (a publisher's `svc.control`, an
   unsigned package's anything but `ipc.basic`) is refused at the spawn with
   `CAP_NOT_GRANTABLE`, like one whose requester cannot give a capability.

   A native image built for the ring-0 loader (`native_abi` 0, [Runtime and
   Packaging](13-runtime-and-packaging.md), "Native Payloads") runs in kernel
   mode, so only the system key's signature admits one: at any other trust --
   publisher, unsigned, allowed -- `wasmos_app_admit` and `wasmos_app_start`
   refuse it with `PROC_SPAWN_RING0_NOT_SYSTEM` (#838). A native image built for
   the ring-3 loader starts at any trust that admits the package. The ring-0
   loader, and this rule with it, goes in the last phase of #175.

   The app kinds are the ones an app may hold whoever published it:
   `dma.buffer` (an app's own memory for a display surface or a device it
   reaches through a driver). Every other kind is critical -- hardware
   (`io.port`, `irq.route`, `mmio.map`, `pci.config`), control of the system
   or of other processes (`system.control`, `spawn.grant`, `svc.control`), a
   system role (`subsystem.register`, `svc.class`, `console.owner`), the
   firmware clock and the inventories -- and only the system key grants it
   (`capability_kind_for_apps` in `capability.c`; a refusal reads `only the
   system key grants it, and the image is a publisher's`).

   A signature that verifies against no trusted key means the package was
   altered or comes from a publisher this system does not know, so the
   process manager refuses the spawn before creating the process
   (`wasmos_app_admit`, `WASMOS_ERR_PROC_SPAWN_UNTRUSTED`) and logs
   `[wasmos-app] refused, signed but verified by no trusted key: <package>`.

   Only the system key is compiled into the kernel. Every other trusted key
   reaches it through the **keyring** service (`src/services/keyring`): at boot
   it lists `/wasmos/system/keys/`, reads each PEM "PUBLIC KEY" file and
   registers every Ed25519 and RSA key with the `keyring_register_key` host
   call, which needs the `keyring.register` capability (a critical kind only
   the keyring's manifest declares). The kernel derives each key's id itself
   (`wasmos_app_trust_register`), accepts an RSA key only with a modulus of
   2048 to 4096 bits (`WASMOS_ERR_KERNEL_KEY_UNSUPPORTED` otherwise), and checks
   a signature record only with the algorithm its key is for; registering the
   system key changes nothing. The kernel verifies RSA-PSS itself, with an
   mbedTLS subset, so admission stays one synchronous check inside the spawn
   and no service sits on the spawn path. Only then does the keyring register
   its service name, and sysinit waits for it (`wait-svc keyring`) before
   starting anything a publisher signed. The build installs its system key
   (`system.pem`), its app key (`apps.pem`) and an RSA test key
   (`rsa-test.pem`, generated once per build directory, whose packages are test
   fixtures) there, and signs with the app key every `examples/` package that
   asks for app kinds only and that the initfs image does not carry -- an
   initfs package starts before the keyring exists (`_signing_seed` in
   `scripts/buildgen/wasmos_rules.py`).

   **Start anyway.** A package no trusted key verifies can still be let start,
   as macOS and Windows let a user open an app from an unidentified developer.
   The kernel keeps an allowlist of package digests -- SHA-512 of the whole
   `.wap` file, signature record included -- registered by the keyring with the
   `keyring_allow_package` host call (`keyring.register` again). A package whose
   signature fails but whose digest is listed is `WASMOS_APP_TRUST_ALLOWED`: it
   is admitted and logged (`[wasmos-app] started anyway, verified by no trusted
   key but allowed: <package>`), and is otherwise no more trusted than an
   unsigned package -- bytecode only, `ipc.basic` only. The digest names exactly
   those bytes, so any later change to the package refuses it again. The
   keyring reads the allowlist from `/wasmos/system/keys/allow.lst` at boot, one
   digest per line in hex, optionally followed by the package path.

   Both kinds of trust are listed and changed at run time through the keyring
   (`abi/opcodes.yaml`, subsystem `keyring`), each request carrying its payload
   in a transfer buffer the sender owns. `KEYRING_IPC_LIST_REQ` describes the
   keys and the allowed packages the keyring registered and needs no
   capability. Neither does `KEYRING_IPC_CA_ROOTS_REQ`, which copies the TLS
   CA roots the keyring holds into a buffer the requesting process owns
   ([Drivers and Services](15-drivers-and-services.md), "The keyring's TLS CA
   roots"): the roots are public, and the copy is the requester's alone. The
   requester, in turn, asks only a `keyring` endpoint whose process holds
   `keyring.register` (`ipc_endpoint_has_cap`), since any process may
   register the name while the keyring is not running. The changes need `keyring.admin`: `KEYRING_IPC_ALLOW_REQ` (a
   digest and the package path), `KEYRING_IPC_ADD_KEY_REQ` (a publisher's PEM
   key), and their withdrawals `KEYRING_IPC_DISALLOW_REQ` and
   `KEYRING_IPC_REMOVE_KEY_REQ`, which name the digest or key id by its
   leading hex digits (8 or more, matching exactly one). The kernel side of a
   withdrawal is `keyring_disallow_package` / `keyring_unregister_key`; the
   compiled-in system key cannot be withdrawn (`WASMOS_ERR_KERNEL_SYSTEM_KEY`).
   A withdrawal refuses the next spawn; a process already running keeps what
   it was granted. A change is either in force and recorded in
   `/wasmos/system/keys/`, or neither: an addition is made in the kernel when the
   request arrives and undone there if it cannot be written; a removal is
   written first (the key's file deleted, `allow.lst` rewritten) and made in
   the kernel only then. The answer comes after both, so an answered change
   survives a restart, and `WASMOS_ERR_KEYRING_PERSIST` means nothing changed.
   A key added at run time is written as `<first 8 hex digits of its
   id>.pem`, or a variant of that 8.3 name when another key's file holds it;
   adding a key the keyring holds already changes nothing. A rewrite of
   `allow.lst` keeps every line the keyring does not own -- comments, lines
   it cannot read, digests the kernel refused -- beside one line per allowed
   digest. `trust list` shows the system key, marked `system`, when its PEM
   file is in the directory; it is not counted among the registered keys. The
   keyring tracks as many keys and digests as the kernel holds, and refuses a
   change past that (`WASMOS_ERR_KEYRING_FULL`). The `trust` utility (`trust list`,
   `allow`, `disallow`, `add-key`, `remove-key`) is the client; the console
   shell holds `keyring.admin`, which follows the requester like the kinds
   below, so only it can run `trust` with effect. A publisher's key may equally
   be trusted by placing its PEM file in the directory before boot.

   **Asking ahead of a start.** `PROC_IPC_APP_VERIFY` reports the trust level
   `wasmos_app_trust` gives the package at a path, without starting it (doc 09,
   "Package Trust Query"), for showing packages as verified, unverified or
   altered. The answer is advisory: every start decides again.
2. **A kind that acts on requests follows the requester.** `system.control`,
   `subsystem.register`, `svc.class`, `console.owner`, `spawn.grant`,
   `svc.control`, `pci.config`, `rtc.efi`, `inventory.device`,
   `inventory.storage`, `keyring.register`, `keyring.admin`, `fs.inspect`, `apps.install`, `sysfs.register` and `keymap.set` are granted only when the process that asked for the
   spawn holds the same kind, or holds `spawn.grant`. Otherwise any process
   could start a signed privileged utility -- `svc kill vt` -- as a deputy and
   steer it with arguments. What the requester holds is taken when the
   process manager receives the request, before it reads the package
   (`pm_requester_cap_mask`), since the requester may be gone by the time the
   child starts. A process the manager created from a package is marked so at
   creation (`process_t.from_image`) and holds what its manifest was granted
   while it runs and nothing once it is exiting; any other process is one the
   kernel runs itself (the init process that spawns the supervisor) and holds
   every kind. The hardware kinds
   (`io.port`, `mmio.map`, `irq.route`, `dma.buffer`) reach only what the
   signed manifest bounds, or what a spawn profile -- which only a
   `spawn.grant` holder can attach -- names, so the signature is their whole
   test.

A spawner may also narrow what the child gets: a watched spawn with
`SPAWN_WATCH_FLAG_CAP_LIMIT` names the kinds the package may declare
(`capability_manifest_name_limit_check`), and a package declaring any other is
refused like one whose requester cannot give a capability -- the reason logged is
`it is outside the limit the spawner set`. The workbench passes the set it read and showed
the user, so a package replaced on disk between that and the spawn cannot start
with the workbench's authority. The workbench itself is a deputy that holds the
shell's kinds: it starts a package for another process only when that process
could have started it itself, or once the user says so in a system-modal window
(doc 20, "Workbench"; #557).

A refusal refuses the spawn: the requester is answered
`WASMOS_ERR_PROC_SPAWN_CAP_NOT_GRANTABLE` instead of a pid, no child is
created, and the reason is logged:
`[pm] refused <capability> to <package>: <reason>`. The start applies the same
decision when it grants, as a second line of defence; it fails the start if the
two ever disagree.

The signature also decides whether a package's WARP AOT code may run. AOT code
executes as native code and skips the checks WARP's compiler emits for the
bytecode, so only a system or publisher package has it used; an unsigned or
allowed one runs from its bytecode
([Runtime and Packaging](13-runtime-and-packaging.md), "AOT Binaries").

A native package's image is decided separately, by its `native_abi`: an image
built for the ring-3 loader starts at any trust that admits the package, and an
image built for the ring-0 loader starts only when the system key signed it
(above, `PROC_SPAWN_RING0_NOT_SYSTEM`).

Consequences for who holds what: the shell (`cli`) holds `svc.control` so the
console user can run `svc`; the vt, which spawns the shell for each console
slot past the first, the terminal, which starts a shell in its window, the
workbench, the graphical session's shell whose Applications menu starts the
terminal, and `apps`, which asks the workbench to start an app for the console
user, hold the shell's capabilities (`system.control`, `svc.control`,
`keyring.admin`, `fs.inspect`, `apps.install`, `keymap.set`);
device-manager and the supervisor hold
`spawn.grant`, so the drivers and services they start get what their signed
manifests declare. Submitting to the supervisor needs `svc.control`, which
makes every `svc.control` holder able to have any signed package started with
its declared capabilities; `svc.control` is therefore the console user's
authority, and only the holders listed under "Requester Checks" hold it.

---

### Device Quiesce

A spawn profile may name the PCI function its device sits at
(`DEVMGR_CAP_PCI_FUNCTION`, `wasmos_spawn_dma_caps_t.pci_function`; only the
descriptor forms can carry it, and the packed spawn forms refuse the bit).
Naming one is a grant like any other cap bit, so it needs `spawn.grant`. The
kernel records the process as the function's driver (`pci_function_attach`)
and, when the process ends, quiesces that function (`pci_quiesce_context`, `src/kernel/pci_config.c`):
Bus Master Enable cleared, INTx Disable set, the MSI and MSI-X enable bits
cleared, then a read-back so the writes have reached the device. This runs
first in the reap -- before the spawner's `PROC_IPC_CHILD_EXITED` is posted and
before the context's IRQ routes, MSI vectors, DMA regions and borrows are
released -- so no frame the device could still write is recycled while it can,
and no supervisor restarts a driver for a device that is still mastering. It
logs `[pci] quiesced <bb>:<dd>.<f>: bus mastering and MSI off for pid <n>`.
It answers whether the context drove a function; only then does the reap end
the context's borrow DMA windows and free their frames. A context that drove
none leaves its windows stranded with their frames allocated
([Transfer Buffers & DMA](12-dma-transfers.md), "Deterministic teardown"; #785).

The device's own state is not reset: its queues still name the old frames, so
a new driver resets the device before it turns bus mastering on again (an MSI
bind through pci-bus does that). A driver that takes no MSI stops its own DMA
engine and then asks pci-bus for bus mastering (`PCI_IPC_BUS_MASTER_REQ`; ata
does). A driver that falls back to INTx resets the device and asks pci-bus to
arm the function for its pin (`PCI_IPC_INTX_ENABLE_REQ`: bus mastering on,
INTx Disable cleared), and puts no work on the device until the answer
(virtio-blk, virtio-rng, virtio-net). A refusal, or a request that cannot be
sent, ends the driver after it resets the device: the function cannot be
armed, and the supervisor's restart is the retry.

Config space is reached through the kernel only: `pci_config_read` /
`pci_config_write` / `pci_config_write_width` (`pci.config`) hold the same lock
as the quiesce across the 0xCF8/0xCFC address/data pair. They do not apply the
ownership rule below, so a holder of `pci.config` -- acpi-bus running AML --
can write a function a driver owns or one the reap retired (TODO(#489)).

A function is *unmanaged* until a spawn profile names it, *owned* by that
process while it lives, and *retired* once its reap has quiesced it, until a
new driver names it. pci-bus arms a function -- MSI and MSI-X enable, MSI
address and data, bus mastering (with an MSI bind, `PCI_IPC_BUS_MASTER_REQ` or
`PCI_IPC_INTX_ENABLE_REQ`), INTx enable (`PCI_IPC_INTX_ENABLE_REQ`)
-- only on behalf of the requesting driver:
`pci_function_check(endpoint, bdf)` before it touches the binding, and
`pci_config_write_for(endpoint, bdf, ...)` for each arming write, which the
kernel performs only while the endpoint's owner drives the function, judged
under the quiesce's lock. A bind a driver sent before it died therefore cannot
re-arm the device after the reap, and no other process can drive an owned
function (`WASMOS_ERR_MSI_NOT_FUNCTION_DRIVER`). A function no profile named
stays open to its first claimant, as before. When a binding passes from a dead
driver to its replacement, pci-bus masks the dead driver's MSI-X entries first,
since their vectors went back to the kernel at its reap.

---

### Capability Checks

`capability_has(context_id, kind)` — basic presence check. Returns 1 if the
mask bit is set, 0 otherwise.

`capability_io_port_allowed(context_id, port)` — returns 1 if the port lies
inside one of the spawn profile's I/O windows. Returns 0 if no profile is
configured; `policy_authorize` then does not consult it, since presence alone
carries the access.

`capability_region_resolve(context_id, region, offset, width, out)` — see
Register Windows above.

`capability_irq_line_allowed(context_id, irq_line)` — returns 1 if the spawn
profile's interrupt list names `irq_line`. Which identifiers exist is the
architecture's: its `irq_register` refuses one it does not route.

`capability_mmio_allowed(context_id)` — returns 1 if spawn profile is
configured and `CAP_MMIO_MAP` bit is set.

`capability_dma_direction_allowed(context_id, direction_flags)` — returns 1
if a spawn profile is configured, `CAP_DMA_BUFFER` is held, and the requested
flags are a subset of `ctx->dma_direction_flags`.

`capability_dma_range_allowed(context_id, base, length)` — returns 1 if the
range `[base, base+length)` is fully contained within any one of the
registered DMA windows. It needs a profile and `CAP_DMA_BUFFER` too, and a range
spanning two adjacent windows is refused.

`capability_dma_max_bytes(context_id)` — returns the context's DMA byte limit, or
0 without a profile or `CAP_DMA_BUFFER`; 0 permits nothing. It bounds each borrow
mapping, and it is the total budget for driver-owned regions, which
`capability_dma_charge` and `capability_dma_refund` account. A
`dma_map_borrow` longer than it is refused with `WASMOS_ERR_DMA_RANGE`
(`hostcall_dma.c`), so a `dma.buffer` budget must cover the largest single
transfer the driver maps, not a page or two. A filesystem that has its block
driver transfer straight into a client's buffer treats a refused direct read
as a refusal of that destination, not of the blocks, and stages the rest of
the request through its own buffer (fs-wfs, `wfs_read.c`); failing the
request instead surfaces in the client as an unrelated error, such as a
missing file.

---

### Policy Enforcement

**Source**: `src/kernel/policy.c`

`policy_authorize(context_id, action, arg0)` answers whether a privileged
operation is allowed, without side effects. Port host calls use
`policy_authorize_io(context_id, port, width)`, which also covers the width of the
access. `policy_require` is the enforcing form: a denial is logged and kills the
caller; only `SYSTEM_CONTROL` uses it.

```c
typedef enum {
    POLICY_ACTION_IO_PORT,        // arg0 = port number
    POLICY_ACTION_MMIO_MAP,       // arg0 unused
    POLICY_ACTION_DMA_BUFFER,     // arg0 unused
    POLICY_ACTION_IRQ_CONTROL,    // arg0 unused (capability presence only)
    POLICY_ACTION_IRQ_ROUTE,      // arg0 = irq_line
    POLICY_ACTION_SYSTEM_CONTROL, // arg0 unused
} policy_action_t;
```

| Action           | Check sequence                                                                           |
|------------------|------------------------------------------------------------------------------------------|
| `IO_PORT`        | 1. `capability_has(CAP_IO_PORT)` 2. If spawn profile: `capability_io_port_allowed(port)` 3. Otherwise, or on refusal: `capability_acpi_opregion_port_allowed(port)` |
| `MMIO_MAP`       | 1. `capability_has(CAP_MMIO_MAP)` 2. If spawn profile: `capability_mmio_allowed()`       |
| `DMA_BUFFER`     | `capability_has(CAP_DMA_BUFFER)` only                                                    |
| `IRQ_CONTROL`    | `capability_has(CAP_IRQ_ROUTE)` only                                                     |
| `SYSTEM_CONTROL` | `capability_has(CAP_SYSTEM_CONTROL)` only                                                |
| `IRQ_ROUTE`      | 1. `policy_authorize(IRQ_CONTROL)` 2. `policy_irq_route_allows(context_id, irq_line)`    |

`IO_PORT` and `MMIO_MAP` permit access with no spawn profile (capability
presence is sufficient when the app has not declared fine-grained constraints).

#### IRQ Route Policy

`policy_irq_route_allows()` is two-tier:

1. If the context has a spawn profile, use `capability_irq_line_allowed` (the
   profile's interrupt list is the policy).
2. Otherwise, fall back to the static name-based whitelist:

```c
static const irq_route_policy_t g_irq_route_policy[] = {
    { "ata",             2u, {14u, 15u} },  // ATA primary/secondary
    { "irq-route-allow", 1u, {1u, 0u}   },  // test app for IRQ 1
};
```

A process whose name is not in the whitelist and has no spawn profile cannot
route any IRQ line, even if it holds `CAP_IRQ_ROUTE`. This is an explicit
default-deny policy for user-space IRQ routing.

The kernel context bypasses this per-line check (`context_id ==
IPC_CONTEXT_KERNEL` short-circuits to return 1); it passes the presence checks
because it holds every capability bit.

---

### Enforcement Points

| Hostcall                                                  | Check                                                              |
|-----------------------------------------------------------|--------------------------------------------------------------------|
| `io_in8/16/32`, `io_out8/16/32`, `io_wait` (port 0x80)     | `policy_authorize_io` with port and width                          |
| `io_region_in*`, `io_region_out*`                         | `capability_region_resolve`                                        |
| `phys_map`, `framebuffer_map`, `mmio_write32`             | `POLICY_ACTION_MMIO_MAP`                                           |
| `region_alloc`                                            | `POLICY_ACTION_DMA_BUFFER` + window and budget checks              |
| `dma_map_borrow`                                          | `POLICY_ACTION_DMA_BUFFER` + direction, size, and window checks    |
| `dma_sync_borrow`, `dma_unmap_borrow`                     | `POLICY_ACTION_DMA_BUFFER`                                         |
| `irq_route_ipc`                                           | `POLICY_ACTION_IRQ_CONTROL`, then `POLICY_ACTION_IRQ_ROUTE` with the line in the architecture's `irq_register` |
| `irq_configure`, `irq_unroute`, `msi_alloc`, `msi_free`   | `POLICY_ACTION_IRQ_CONTROL`                                        |
| `irq_ack`                                                 | Verifies `owner_context_id` in route table                         |
| `system_halt`, `system_reboot`                            | `POLICY_ACTION_SYSTEM_CONTROL` via `policy_require`                |
| `pci_config_*`, `rtc_efi_*`, `keyring_*`, `klog_register_ring` | `capability_has` with the kind named under Capability Kinds   |

---

### Structural Invariants

1. **Kernel context is omnipotent.** Context id 0 holds every capability bit
   at init and bypasses the IRQ policy table.

2. **Spawn profile is optional but binding once set.** Without a profile,
   only capability presence is checked for I/O ports and MMIO (permissive); a DMA
   mapping is refused, and an IRQ line needs the name whitelist. Once set, the profile
   enforces strict per-operation limits that cannot be widened by the process.

3. **IRQ routing requires two passes.** `CAP_IRQ_ROUTE` grants the right to
   route IRQs in principle; `policy_irq_route_allows` then checks which
   specific lines are permitted. Both must pass.

4. **DMA capability is presence-only at the policy layer.** Fine-grained
   DMA direction, range, and size constraints are enforced by the DMA hostcall
   layer itself (`src/kernel/hostcall_dma.c`) using capability queries,
   not by `policy_authorize`.

5. **All capability state lives in the kernel.** WASM processes cannot read
   or modify capability records. The capability list is in kernel memory and
   is never exposed to WASM linear memory.
