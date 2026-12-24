## Device Lifecycle: Arrival, Removal and Hotplug

> **Documentation status: Design proposal.** The ABI below is declared in `abi/` and
> served by none of the services yet, except the exit reason
> `PROC_EXIT_REASON_DEVICE_GONE`, which the process manager records and
> `proc_exit_reason` reports, and the ACPI namespace path in the device
> descriptor, and device-manager's record lifecycle: the record table,
> `DEVMGR_UNPUBLISH_DEVICE_DESC`, the publisher check and the publisher-death
> hold (#717). "What Exists" describes the source. The work
> is tracked by #250 and the
> issues named in "Implementation Order".

**Related**: [Process and IPC](09-process-and-ipc.md) (exit status and reason,
watched spawn, class events), [Capability and Policy](10-capability-and-policy.md)
(device quiesce), [Drivers and Services](15-drivers-and-services.md) (the
supervisor), [Device Manager](16-device-manager-and-bus-enumeration.md),
[Filesystem Stack](18-filesystem-stack.md), [Virtual Terminal](19-virtual-terminal.md),
[Networking](22-networking-virtio-net-and-stack.md),
[ABI IDL and Error Model](34-abi-idl-and-error-model.md),
[Partition Manager](36-partition-manager-and-block-identity.md),
[Volume Manager](37-volume-manager.md), [sysfs](40-sysfs.md).

---

### Goal

Devices come and go while the system runs, on every bus. A device that leaves
takes its driver with it, and that driver is not restarted; everything above
the device -- mounts, partitions, input focus, network interfaces -- unwinds
without hanging and without a panic; and a device that returns is matched by
its rules again and comes back where it was. The model is bus-agnostic: PCI
Express native hotplug, USB, a restarted bus provider and the `debug.hotplug`
test provider all drive the same record lifecycle in the device manager.

### What Exists

- **Arrival.** pci-bus and acpi-bus publish their records once, at boot
  (`DEVMGR_PUBLISH_DEVICE_DESC`, `DEVMGR_PUBLISH_ACPI_DEVICE_DESC`), and the
  device manager matches rules against them and spawns drivers. Block devices
  and volumes are published whenever they appear.
- **Retirement** of block devices and volumes is orderly and refusable:
  fs-manager refuses to unmount a busy mount, and
  `DEVMGR_UNPUBLISH_BLOCK_DEVICE` / `_VOLUME` retire the inventory record (doc
  36, "Rescanning a table").
- **Removal.** The device manager serves `DEVMGR_UNPUBLISH_DEVICE_DESC`,
  refuses a publication of another live publisher's identity, and holds a
  dead publisher's records for adoption ("Publication and Removal"). No
  publisher sends a removal yet, a supervised driver is retracted without
  `SUPERVISOR_UNIT_FLAG_DEVICE_GONE` (#718), no event announces it (#719), and
  a removed volume's mounts stay attached (#721).
- **Driver death is a restart.** The supervisor respawns a unit by its policy,
  clients rebind through name watches, and the partition manager holds I/O and
  resends it to the successor (doc 36). For a device that is gone, each of
  these is wrong.
- **Class removal is announced** (`SVC_CLASS_EVENT_REMOVE`), but every consumer
  treats a vanished provider as one that is restarting.
- **Device quiesce at a driver's end.** The kernel turns off bus mastering and
  interrupts of the PCI function a driver held, before its frames are recycled
  (doc 10, "Device Quiesce"). A driver killed because its device left needs
  nothing more.

---

### Three Ends

A device's driver can stop running for three reasons, and they are kept
apart, because each needs a different response from everything above it.

| End | What happened | Refusable | Response |
|-----|---------------|-----------|----------|
| **Restart** | The driver died; the device is still there. | -- | Respawn, rebind, hold and resend I/O. (Exists.) |
| **Retirement** | Someone asks for a device to be withdrawn. | Yes | A busy device refuses. (Exists for block devices and volumes.) |
| **Removal** | The hardware is gone. | No | Everything above it unwinds; work in flight fails with `WASMOS_ERR_DEVMGR_DEVICE_GONE` (or the subsystem's own gone code, `WASMOS_ERR_BLOCK_DEV_GONE`). |

A **cooperative removal** -- a PCIe attention button, an eject -- is a
retirement: it may be refused while the device is busy, and once accepted it
proceeds exactly as a removal does.

A bus provider that ends is the removal of every record it published,
followed, when it is restarted and enumerates again, by the arrival of each
device it still finds. A restart of the provider is not a restart of the
drivers below it: their records are gone, so they are stopped.

---

### Device Records

#### Identity and generation

Every device record carries two values.

- **Identity** names the place the device occupies: the same PCIe slot, USB
  port or ACPI namespace node gives the same identity, whatever is plugged into
  it. It is a string the publisher derives from the bus, never allocated.
- **Generation** names one arrival of a device at that place. The device
  manager stamps every record it accepts with the next value of a 32-bit
  serial that is never reused while the system runs, starting at 1. Publishers
  keep no generation state: a bus provider that restarts and publishes the same
  device again cannot repeat a generation its previous instance was given.

The pair is the record's full name; the generation alone is unique, so events,
sysfs tokens and every other reference that needs no identity name a record by
its generation. A request that names a generation which is not the live
record's is refused with `WASMOS_ERR_DEVMGR_STALE_GENERATION`, never applied to
whatever now occupies the place.

This is the model of Linux's `diskseq` (a sequence number the kernel gives
every disk it creates, so a reused `/dev/loopN` cannot be mistaken for the disk
that held the name before) and of the IOKit registry entry ID (an identifier
the registry assigns to each entry, never reused while the system runs, beside
its location in the tree): identity comes from the bus, the incarnation from
the registry.

#### Identity per subsystem

| Subsystem | Identity | Source |
|-----------|----------|--------|
| `pci` | `pci:BB:DD.F` | the function's bus, device and function; a hot-added device behind a root port keeps the bus the firmware gave that port |
| `acpi` | `acpi:` and the device's absolute namespace path (`acpi:\_SB_.COM1`); a board device acpi-bus knows from the board, not the namespace, `acpi:board:<HID>@<MMIO base>` (`acpi:board:PL031@09010000`) | `wasmos_acpi_device_desc_t.path` (version 2) |
| `block` | the descriptor's `canonical_id` | unchanged (doc 36) |
| `volume` | the descriptor's `canonical_id` | unchanged (doc 37) |
| `debug` | `debug:<n>`, the test provider's slot | `debug.hotplug` |

An identity is at most `DEVMGR_IDENTITY_MAX` bytes, NUL included. A publisher
that cannot fit one fails the publication rather than truncating it, because a
truncated identity names a different place.

The unit a driver runs as keeps its name from today (`virtio_blk@pci:00:04.0`):
a unit names the device the driver serves, and a restarted driver keeps it. A
removed device's unit is retracted before the next generation's driver is
submitted (Removal, below), so the two never hold the name at once.

#### The record table

Records live in a growable table keyed by identity, each holding its
generation, its publisher's context, its subsystem's attributes and what its
rules spawned for it. Rule state that is bookkept per record today -- which
rules spawned for a record, which are queued, which gave up -- moves into the
record, so it leaves with the record. There is no fixed record cap: the table
grows until the device manager's heap is exhausted, and a publication that
cannot be recorded is logged and dropped.

---

### Publication and Removal

**Publication.** A publisher sends a record as today; the device manager
stamps it with a generation. A publication whose identity already names a live
record of the same publisher is a republication of that device: the record is
updated in place, its generation unchanged. One whose identity names another
publisher's live record is refused (`WASMOS_ERR_DEVMGR_IDENTITY_TAKEN`) and
logged, unless that record is orphaned (Publisher death, below): an orphan is
adopted by the publication, which makes its sender the publisher and is
otherwise a republication.

**Removal.** `DEVMGR_UNPUBLISH_DEVICE_DESC` removes one record of any
subsystem. The request names the subsystem, the identity and, optionally, the
generation (0 for the live one) in a `wasmos_devmgr_unpublish_desc_t` the
publisher owns. It is accepted only from the record's publisher, holding the
inventory capability for its subsystem (doc 16, invariant 5;
`WASMOS_ERR_DEVMGR_NOT_PUBLISHER`). It is not refusable for any other reason:
the publisher reports that the hardware is gone, and the device manager does
not ask anyone whether that is convenient. For a removed record, in this
order, the device manager

1. stops every driver it spawned for the record: a supervised unit is
   retracted for removal (below), an unsupervised driver killed with reason
   `DEVICE_GONE`;
2. re-arms the rules that matched it, so the next generation is matched as a
   new device: the rule bookkeeping is the record's and leaves with it;
3. drops the record and unregisters its sysfs directory;
4. cancels a spawn still in flight for it: the process is killed with reason
   `DEVICE_GONE` as soon as the spawn's answer names it, and a submitted
   unit is retracted once the supervisor accepts it;
5. publishes `DEVMGR_EVENT_REMOVE`.

The stops are queued and sent as the device manager's request slots allow, so
a removal of many records is never refused for want of one.

The removal is answered (`DEVMGR_UNPUBLISH_RESP`) once the record is dropped,
before the drivers have ended.

`DEVMGR_UNPUBLISH_BLOCK_DEVICE` and `DEVMGR_UNPUBLISH_VOLUME` remain the
orderly retirement of a block device or volume, a request the caller makes once
fs-manager has agreed to unmount; `DEVMGR_UNPUBLISH_DEVICE_DESC` with subsystem
`block` or `volume` is the removal of one, which no mount refuses (Storage,
below).

**Publisher death.** A publisher that ends -- crashed, killed or exited --
orphans every record it published. The device manager learns of the end from
the peer hangup on `devmgr.inv` (doc 09), whose messages arrive in order, so
the hangup precedes any publication by a successor. An orphan is held for
`WASMOS_BLOCK_HOLD_MS`, the window a block client holds a disk's transfers
through a driver restart (`abi/constants.yaml`, `block_hold`):

- a publisher that republishes the identity within the hold -- the restarted
  driver of a disk, a restarted bus service -- adopts the record: the same
  generation, its drivers untouched, its rules not matched again. A
  supervised restart is therefore invisible above the record, as it is above
  the block client;
- an orphan not republished when the hold ends is removed as above. The
  orphans due together go deepest first: a volume, then a partition, then a
  whole disk, then a PCI or ACPI device.

A restart that takes longer than the hold, or a publisher that is not
restarted, is the removal of what it published and the arrival of whatever it
publishes later.

---

### The Device-Gone Exit Reason

`PROC_EXIT_REASON_DEVICE_GONE` is a process's end because the device it drove
is gone. It is neither a failure nor a clean stop, and every policy that
restarts things treats it as final.

- **A driver that finds its device gone** -- a register read returns all ones,
  a USB transfer reports the device detached -- ends itself with the
  `proc_exit_reason(code, PROC_EXIT_REASON_DEVICE_GONE)` host call. The kernel
  accepts `EXITED` and `DEVICE_GONE` from a process ending itself and refuses
  any other reason (`WASMOS_ERR_PROC_PM_BAD_EXIT_REASON`), returning to the
  caller, except `START_FAILED` from a process that has not announced
  readiness: an entry that refuses to start never started (a ring-3 native
  image's start file records it when the entry refuses the API version, as
  the ring-0 loader does for its start). `TRAPPED`, `FAULTED` and `KILLED`
  are recorded only by whoever caused them. `proc_exit(code)` is `proc_exit_reason(code,
  PROC_EXIT_REASON_EXITED)`. A native driver's API table has no exit-with-reason
  entry yet, so such a driver records the reason only through its parent's kill
  (#718).
- **A driver stopped because its record was removed** is killed with that
  reason. `PROC_IPC_KILL` takes the reason in `arg2`: 0 or
  `PROC_EXIT_REASON_KILLED` for `KILLED` (0 is what every existing caller
  sends), or `PROC_EXIT_REASON_DEVICE_GONE`; any other value is refused with
  `WASMOS_ERR_PROC_PM_BAD_EXIT_REASON`. Only the target's parent may kill it,
  as today.
- **Recording the reason takes no authority**: any process may end itself
  with it, and any parent may kill its child with it. What makes it final is
  the supervisor's judgment: it counts a `DEVICE_GONE` end as final only for a
  unit started for a device record (a `<template>@<identity>` unit the device
  manager submitted); any other unit's `DEVICE_GONE` end is a failure, so a
  unit cannot opt out of its restart policy by naming the reason (#718).
- **The supervisor** retracts a unit for removal when the request's
  `wasmos_supervisor_unit_desc_t` carries `SUPERVISOR_UNIT_FLAG_DEVICE_GONE`:
  the instance is killed with reason `DEVICE_GONE`, nothing is restarted, no
  end counts as a failure, and the reply is deferred until the instance has
  ended, so the device manager submits the next generation's driver only once
  the unit's name is free. Any end with reason `DEVICE_GONE` -- also one the
  driver chose itself -- stops the unit whatever its restart policy, `always`
  included, and is not counted against its restart intensity. A `critical`
  unit is never retracted, as today (`WASMOS_ERR_SUPERVISOR_CRITICAL`).
- **The device manager's spawn retry** (doc 16, invariant 7) retires the rule
  for the device on a `DEVICE_GONE` end before READY, instead of retrying it,
  and logs "<path> lost its device". Status 0 before READY still means the
  driver declined the device; the two stay distinct.

`PROC_IPC_WAIT`, `PROC_IPC_STATUS`, the watched-spawn exit event and
`/sys/units/<unit>/exit` report the reason like any other.

---

### Events and the Record Listing

**Subscribing.** `DEVMGR_SUBSCRIBE_REQ` registers a notify endpoint the
subscriber owns, with a mask of subsystems (`DEVMGR_RECORD_KIND_*` bits), in a
`wasmos_devmgr_subscribe_desc_t` the subscriber owns. It is open to every
sender. The answer carries the event sequence number at the moment of
subscribing. `DEVMGR_UNSUBSCRIBE_REQ` ends a subscription. A subscriber that
ends is forgotten on the peer hangup its `DEVMGR_SUBSCRIBE_REQ` owes it
([Process and IPC](09-process-and-ipc.md), "Peer Hangup"): the hangup names
the sender's endpoint and context, not the notify endpoint, so the device
manager keeps each subscription by the subscriber's context and drops every
subscription of the context the hangup names.

**Events.** Every accepted publication and every removal is an event, pushed
as `DEVMGR_EVENT_NOTIFY` to each subscriber whose mask covers it:
`arg0 = DEVMGR_EVENT_ADD | DEVMGR_EVENT_REMOVE`, `arg1 = DEVMGR_RECORD_KIND_*`,
`arg2 = generation`, `arg3 = sequence`. The sequence counts events from 1, one
per event of any subsystem, and orders events against a listing (below); with
a mask, gaps in it are expected. A notification is fire-and-forget, like a
class event: one that finds the subscriber's queue full is dropped, and the
device manager neither waits nor retries, because a slow subscriber must not
stall a removal. The listing is the authority and the events are hints: a
subscriber that must not miss a removal lists the records again after each
burst of events it handles and compares generations.

**Listing.** `DEVMGR_LIST_RECORDS_REQ` writes the live records into a buffer
the caller owns and lends READ|WRITE: a `wasmos_devmgr_list_desc_t` (the
subsystem mask, an optional generation to report only that record, a cursor
and a capacity) followed by room for `capacity` `wasmos_devmgr_record_entry_t`
(subsystem, generation, publisher pid, the number of drivers running for it,
identity). The device manager writes up to `capacity` entries from the cursor
in generation order, then the total it holds, the count written, the cursor to
continue from and the current event sequence. Cursors are generations, so a
record removed between two pages does not shift the next page. A subscriber
lists the records once after subscribing and applies only events with a
sequence above the listing's.

`devmon`, a utility, subscribes, prints a snapshot from the listing and then
one line per event (`add` / `remove`, subsystem, identity, generation, the
driver bound) until it is interrupted. The integration tests read it as their
observable.

---

### Consumers

#### Storage

A storage removal unwinds top down and asks no one's permission.

1. The partition manager sees its disk's record removed (an event, or its
   backend's `DEVICE_GONE` end). Its hold window applies to a restart only: a
   removal fails held I/O at once with `WASMOS_ERR_BLOCK_DEV_GONE`. It removes
   the partitions it published from the disk, deepest first, with
   `DEVMGR_UNPUBLISH_DEVICE_DESC`, skipping the veto a retirement would ask
   for; the volume manager likewise removes the volumes on them.
2. fs-manager is told to **force-detach** every mount on a removed volume:
   open handles fail `WASMOS_ERR_BLOCK_DEV_GONE`, mounts nested below the mount
   point are detached first, the mount point is removed, parent mounts are
   untouched, and the filesystem driver is stopped. A module read through the
   mount -- the process manager spawning from it -- fails with a specific code
   instead of waiting.
3. The class instance unregisters, as on a driver's end today.

A device that returns is a new generation: the volume rule matches the
volume's uuid and remounts it at the same path. Doc 36's "A disk whose driver
is gone for good" gap is closed by step 1.

#### Input

`kbd` and `mouse` become classes with one instance per device, as `block` is,
so a second keyboard is a second provider and not a replacement. The vt and the
compositor subscribe to the class and merge every provider's input: modifier
state is kept per device and merged for the consumer, and a removed provider's
held keys and buttons are released (synthetic break codes, button-up), while
the others keep working. An absolute pointer reports through
`MOUSE_IPC_ABS_NOTIFY`, which the compositor maps to the screen and merges with
relative pointers; virtio-tablet is its first user.

#### Network interfaces

Interface removal follows Linux. A removed NIC's interface is unregistered with
its addresses, routes and neighbour entries. A socket bound to the interface
fails with a "no device" code; an established connection on one of its
addresses is not aborted but stalls and ends by the normal TCP retransmission
or keepalive timeout, unless the address is reachable through another
interface; UDP sends get "network unreachable" from the route lookup; wildcard
listeners survive. The interface's configuration (a static address or DHCP, its
name) is kept by the net-stack, keyed by the NIC's stable identity, and applied
again when the NIC returns. A driver restart keeps today's detach and rebind
(doc 22): only a removal tears the interface down.

#### sysfs

device-manager's `devices/` directories register when a record is published
and unregister when it is removed. A record's tokens carry its generation
(`group | generation | attribute`), so a render for a removed record answers
"node gone" and never shows the record that took its place (doc 40,
"Lifetimes").

---

### Ordering

- **Removal racing the next arrival.** The next generation of an identity is
  accepted as soon as the old record is dropped. Its supervised driver is
  submitted only when the old unit's deferred retraction has been answered, so
  the unit name is free; an unsupervised driver may start while the old one is
  ending, since the kernel's quiesce and the old process's grants are per
  process.
- **Removal while a consumer is mid-request.** Every request in flight to a
  removed device's driver fails: the driver's endpoint hangs up, a consumer
  holding a request fails it with its subsystem's gone code, and a consumer that
  would resend to a successor resends only on a restart (the class instance
  re-registered with the same identity and no removal event in between).
- **Removal of a parent.** Removing a bridge, a hub or a disk removes its
  subtree, deepest first; a publisher that ends removes everything it
  published the same way.
- **Stale references.** Every message that names a record by generation is
  checked against the live record; a stale one is refused, never applied to the
  current occupant of the identity.

---

### Test Vehicles

| Vehicle | Arches | Exercises | Cannot |
|---------|--------|-----------|--------|
| `debug.hotplug`, a virtual bus provider (kernel-command-line gated like the other `debug.*` knobs, never in a default boot) with a trivial driver for its records and a RAM-backed block device | both | the record lifecycle, generations, spawn races, publisher death, surprise removal of storage under a live mount, deterministic loops | real hardware, DMA quiesce |
| PCIe native hotplug on `pcie-root-port` (virtio-blk, -net, -keyboard, -tablet) | both | real drivers, quiesce, storage unwind on a real disk, input merge, a NIC removed | true surprise removal: QEMU's `device_del` is cooperative |
| USB | both (xHCI) | surprise removal, hubs as subtrees | -- |

`hpctl add|remove|kill-provider <slot>` asks `debug.hotplug` to publish or
remove a record, or to end; the tests drive arrival and removal through it on
the serial console.

---

### ABI

Declared in `abi/` (errors, opcodes, constants) and
`src/drivers/include/wasmos_driver_abi.h` (descriptors).

| Item | Kind | Meaning |
|------|------|---------|
| `PROC_EXIT_REASON_DEVICE_GONE` | constant (6) | the device the process drove is gone |
| `proc_exit_reason(code, reason)` | host call | end the caller with `EXITED` or `DEVICE_GONE` |
| `PROC_IPC_KILL` `arg2` | opcode argument | the reason: 0 (`KILLED`) or `DEVICE_GONE` |
| `SUPERVISOR_UNIT_FLAG_DEVICE_GONE` | flag in `wasmos_supervisor_unit_desc_t` (version 2) | retract for removal: kill with `DEVICE_GONE`, answer once ended |
| `DEVMGR_UNPUBLISH_DEVICE_DESC` | opcode, `wasmos_devmgr_unpublish_desc_t` | remove one record of any subsystem |
| `DEVMGR_SUBSCRIBE_REQ` / `DEVMGR_UNSUBSCRIBE_REQ` | opcodes, `wasmos_devmgr_subscribe_desc_t` | subscribe a notify endpoint to record events |
| `DEVMGR_EVENT_NOTIFY` | opcode | one record event: kind, subsystem, generation, sequence |
| `DEVMGR_LIST_RECORDS_REQ` | opcode, `wasmos_devmgr_list_desc_t` + `wasmos_devmgr_record_entry_t` | list the live records |
| `DEVMGR_IPC_RESP` / `DEVMGR_IPC_ERROR` | opcodes | the answers to the requests above but unpublish |
| `DEVMGR_RECORD_KIND_*`, `DEVMGR_EVENT_*`, `DEVMGR_IDENTITY_MAX` | constants | subsystems, event kinds, identity length |
| `wasmos_acpi_device_desc_t` version 2 | descriptor | appends the namespace path |
| `devmgr.DEVICE_GONE`, `devmgr.STALE_GENERATION`, `devmgr.BAD_DESCRIPTOR`, `devmgr.IDENTITY_TAKEN` | errors | removed record, stale generation, malformed request, identity held by another publisher |
| `proc_pm.BAD_EXIT_REASON` | error | a reason the caller may not record |

The opcodes, the descriptors and the devmgr codes are declared ahead of their
service: the device manager answers the new requests with
`WASMOS_ERR_DEVMGR_UNSUPPORTED_QUERY` until hotplug Phase 1 (#717)
and Phase 3 (#719), and the supervisor refuses
`SUPERVISOR_UNIT_FLAG_DEVICE_GONE` with `WASMOS_ERR_SUPERVISOR_BAD_DESC`
until Phase 2 (#718).

---

### Implementation Order

1. Design and ABI (this document), with what the ABI cannot be declared
   without: the `proc_exit_reason` host call, the native `EXIT_REASON`
   syscall, the `PROC_IPC_KILL` reason, the ACPI namespace path in the
   descriptor, and the device manager and supervisor refusing the rest. Done in #716.
2. Device-manager record lifecycle: the growable record table, generations,
   `DEVMGR_UNPUBLISH_DEVICE_DESC`, the publisher-death sweep, rule re-arming,
   records keyed by the ACPI namespace path acpi-bus already sends (descriptor
   version 2, step 1). Host-tested. #717
3. The device-gone exit reason in the supervisor and the device manager's
   spawn retry; retraction for removal. #718
4. Events, the record listing, `devmon`, and the `debug.hotplug` provider with
   `hpctl`; an integration test of arrival, removal, replug, removal during a
   spawn, a stale generation and provider death. #719, #720
5. Storage unwind: fs-manager force-detach, partition and volume managers
   failing held I/O and removing children. #721
6. Input merge and `MOUSE_IPC_ABS_NOTIFY`. #722
7. Network interface removal. #723
8. PCIe native hotplug in pci-bus, with the harness's QMP `device_add` /
   `device_del` helpers. #724, #725
9. sysfs `devices/` tokens by generation (doc 40, step 7), with step 2.

USB is a consumer of this lifecycle and is planned separately (#250).

---

### Invariants

1. **A removal is never refused.** Only a retirement can be, and a cooperative
   removal is a retirement until it is accepted.
2. **A generation is never reused** while the system runs, and a request naming
   a generation that is not the live record's is refused.
3. **A device-gone end of a device's unit is final.** No policy restarts a
   unit started for a device record that ended with
   `PROC_EXIT_REASON_DEVICE_GONE`, and no restart counter counts it; any other
   unit ending with that reason has failed.
4. **Only a record's publisher removes it**, and a publisher's end removes
   everything it published.
5. **Restart and removal reach consumers as different events.** A consumer
   that holds and resends does so on a restart only; on a removal it fails what
   it holds.
6. **No wait on a departing device.** Nothing waits for a removed device's
   driver to answer; work in flight fails with the subsystem's gone code.
