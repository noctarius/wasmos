## Partition Manager and Block Device Identity

> **Documentation status: Mixed reference and proposal.** §1 (block identity) and
> §2 (the partition manager) are implemented. Filesystems do mount on partitions,
> but the shipped mount policy matches the VOLUME a partition holds
> ([Volume Manager](37-volume-manager.md)) rather than the partition itself: the
> partition matchers of §3 are implemented and no shipped rule uses them. A
> partition label that supplies its own mount path, and the gaps under Open
> Items, are not implemented.

**Sources**: `src/drivers/block/partition/`, `src/services/device_manager/device_manager.c`,
`src/services/device_manager/device_manager_rules.c`, `src/drivers/block/ata/ata.c`,
`src/drivers/block/virtio_blk/virtio_blk.zig`, `src/drivers/fs/fat/`,
`src/utils/blkinfo/blkinfo.c`, `src/utils/partprobe/partprobe.c`, `abi/opcodes.yaml`, `abi/constants.yaml`,
`abi/errors.yaml`, `scripts/initfs.<arch>.toml`, the devmgr rule files.

**Related**: `architecture/16-device-manager-and-bus-enumeration.md` (rule
engine, block registry, spawn state machine),
`architecture/18-filesystem-stack.md` (mount namespace, FAT backend),
`architecture/15-drivers-and-services.md` (driver spawn and class discovery).

---

### Why

This section records the problem the design answers.

Three decisions that belong to the disk were written into rule files, and one of
them into a filesystem driver. A block rule named four things at once:

```
SUBSYSTEM=="block", DRIVER=="ata", ATTR{unit}=="0", ENV{MOUNT}="/boot", RUN+="system/drivers/fs_fat.wap"
```

which disk, which filesystem driver, where it mounts — and, by omission, which
*region* of the disk. The region was decided by the FAT driver, which parsed the
MBR itself and mounted *the first FAT partition*. A second filesystem would have
needed its own copy of that logic, and "the first FAT partition" is not
necessarily the partition the rule meant.

QEMU's vvfat (`-drive format=raw,snapshot=on,file=fat:${BUILD_DIR}/esp`) presents a
classic MBR, not a raw FAT volume and not a GPT:

```
offset 0x1B8:  fa fd 1a be          MBR disk signature 0xBE1AFDFA
offset 0x1BE:  80 01 01 00 06 …     bootable, type 0x06 (FAT16), start LBA 63
offset 0x1FE:  55 aa
```

`/boot` is that shape, and stays that shape: UEFI does not force GPT here — OVMF
boots the removable-media path `\EFI\BOOT\BOOTX64.EFI` (`BOOTAA64.EFI` on aarch64) off an MBR FAT partition
— and vvfat has no GPT mode, so a directory-backed drive cannot carry a GPT.

`/user` is not directory-backed. It is a raw image built by
`scripts/make_gpt_image.py` (protective MBR, GPT header and backup, one FAT16
volume labelled `user`), attached with `-drive format=raw,file=<build>/user.img`.
The image is built from `userfs/` at build time, so files still travel from the
host into the volume; what is lost is live read-write directory sharing, which
nothing depended on.

Mount policy must therefore work for MBR and GPT disks alike.

---

### Model

Three pieces.

1. **Block identity is a descriptor.** A block device is described by a
   struct delivered over a transfer buffer, not by fields packed into IPC
   arguments and a class-instance integer.
2. **A partition manager service** parses partition tables and publishes each
   partition as a block device in its own right, proxying block I/O with an LBA
   offset and a bounds clamp. A cache flush is proxied too, with no offset: it
   commits the whole disk's cache, which covers the partition.
3. **Mount policy reads a descriptor.** Rules match partition attributes, or, as
   every shipped rule does, the attributes of the volume on the partition.

---

### 1. Block Identity — implemented

#### The problem with the packed instance

Before the descriptor, the `block` service class instance was
`(backend << 8) | unit`. Addressing a partition needs a third field, and the next
attribute after that needs a fourth. `DEVMGR_PUBLISH_BLOCK_DEVICE` had the same
shape: unit, present and active bits, and backend spread across four `int32`
arguments, with `sector_count` occupying one of them — which capped a reportable
disk at 2 TiB. The rule matcher inherited that ceiling, because its vocabulary
cannot exceed what the publish encoding carries.

#### The descriptor

```c
typedef struct __attribute__((packed)) {
    uint32_t version;          /* BLOCK_DESCRIPTOR_VERSION (1)              */
    uint32_t backend;          /* BLOCK_BACKEND_*                          */
    uint32_t unit;
    uint32_t partition;        /* 0 = whole disk, else partition-table slot */
    uint32_t scheme;           /* PARTITION_SCHEME_NONE / _MBR / _GPT       */
    uint32_t fs_type;          /* FS_TYPE_UNKNOWN from every publisher      */
    uint32_t sector_bytes;
    uint32_t flags;            /* BLOCK_DESCRIPTOR_FLAG_*                   */
    uint64_t lba_start;        /* absolute, on the underlying disk          */
    uint64_t lba_count;
    uint8_t  type_guid[16];    /* GPT partition type; zero under MBR        */
    uint8_t  part_guid[16];    /* PARTUUID; zero under MBR                  */
    uint8_t  mbr_type;         /* MBR type byte; zero under GPT             */
    uint8_t  reserved[7];      /* pads the fixed head to 88 bytes           */
    char     label[144];       /* BLOCK_DESCRIPTOR_LABEL_MAX; PARTLABEL     */
    char     canonical_id[64]; /* BLOCK_DESCRIPTOR_ID_MAX; block:ata:0      */
} wasmos_block_descriptor_t;   /* 296 bytes */
```

`backend` is `BLOCK_BACKEND_UNKNOWN` (0), `_ATA` (1) or `_VIRTIO_BLK` (2);
`scheme` is `PARTITION_SCHEME_NONE` (0), `_MBR` (1) or `_GPT` (2); `flags` holds
`BLOCK_DESCRIPTOR_FLAG_PRESENT` (0x1), `_ACTIVE_SERVICE` (0x2) and `_READ_ONLY`
(0x4). A reader drops a descriptor whose `version` it does not know. The
filesystem type of a partition is on its volume descriptor
([Volume Manager](37-volume-manager.md) §9).

The padding is load-bearing. The C declaration is `packed` and the Zig mirror in
`src/libc/zig/driver.zig` is a plain `extern struct`; the two describe the same
bytes only because every field sits at its natural alignment and the total is a
multiple of 8, so neither compiler inserts anything. Without the pad they differ
by four bytes at the tail — a disagreement no field-by-field review would show.
Both sides assert the size and the individual offsets at compile time, and
`tests/unit/test_block_descriptor.c` pins the same numbers from the C side.

`lba_start` and `lba_count` are 64-bit because the descriptor is a byte payload
in a transfer buffer, not a set of IPC arguments — the "no 64-bit value crosses
a boundary" rule constrains message arguments, which this is not.

Transfers carry a 64-bit LBA too. `BLOCK_IPC_READ_REQ` and `BLOCK_IPC_WRITE_REQ`
name a `wasmos_block_request_t` in a buffer the client owns (`arg0` = buffer id,
`arg1` = byte offset, `arg2` = size):

```c
typedef struct __attribute__((packed)) {
    uint32_t version;       /* BLOCK_REQUEST_VERSION (1)                     */
    uint32_t target;        /* the device's class instance; 0 = the only one */
    uint64_t lba;
    uint32_t sector_count;
    uint32_t dst_kind;      /* BLOCK_DST_XFER_BUFFER (1); 0 is refused       */
    uint32_t reserved;      /* zero                                          */
    int32_t  dst_buffer_id; /* the destination transfer buffer: the object   */
    int32_t  dst_borrow_id; /* the client's grant; never mapped by a server  */
    uint32_t dst_offset;
} wasmos_block_request_t;   /* 40 bytes */
```

The destination is always a transfer buffer the sender lent the server, and a
server acts on it with the borrow `xfer_buffer_lent_borrow` resolves for the
sender: WRITE to land a read, READ to take a write from. A request naming any
other kind is refused with `block_dev.DESTINATION_KIND`, and one naming a buffer
the sender did not lend with `block_dev.NOT_LENT`. Kind 0 once named a
destination by physical address; a server that honoured it pointed its device
at memory nobody granted ([DMA Transfers](12-dma-transfers.md)).

What a backend can address is its own limit: ATA uses 28-bit commands and refuses
an LBA above 0x0FFFFFFF (128 GiB), and virtio-blk handles requests as 32-bit LBAs.

#### Identity and the class instance

The canonical id string is the identity, and the **publishing backend** assigns
it — `block:ata:0`, `block:virtio-blk:40`. Partitions extend it with a `p<slot>`
suffix (`block:virtio-blk:40p1`), using `p` for the same reason Linux writes
`nvme0n1p1` rather than `sda1`: our device names end in a digit, so `ata01` would
be ambiguous.

The device manager used to synthesize these ids itself, spelling ATA disks
`block:pci:BB:DD.FF:ata<unit>` at the storage controller's address. That form is
gone, for a reason worth recording: the ATA driver declares `[[regions]]`, so it
is spawned by module index with no startup arguments and never learns its own bus
address. The device manager knew one only because it had matched the rule, and
attaching it to disks it had not probed is exactly what put the ATA controller's
location on virtio disks that were nowhere near it. A consumer inventing an
identity for a device it never probed is the failure mode, not the address
format.

The cost is that two IDE controllers still collide, both calling their disks 0
and 1. Separating them needs the bus address in the id, which needs the driver to
be told its own — today an either/or with its declared I/O windows (see the
spawn-argument `TODO` in `device_manager.c`).

The class instance is an **opaque 32-bit fingerprint** of that string,
carrying no decodable meaning:

- FNV-1a 32 over the canonical id, not SHA-256. The fingerprint is an index key,
  not a security primitive, and FNV-1a is ten lines in both C and Zig — which
  matters because the ATA driver (C), the virtio-blk driver (Zig) and the
  partition manager (Zig) must all compute the same value for the same string.
  `hash_id` keeps its SHA-256 hex form for display.
- A client that knows the id it wants computes the fingerprint locally and
  matches without a round trip. A client that is enumerating asks each provider
  for its descriptor.
- A collision surfaces as a refused registration, because
  `service_class_registry_add` already refuses a second owner for a live
  `(class, instance)`. Loud, not silent aliasing.

#### Identity ladder

For rule matching, strongest to weakest:

| Rank | Attribute            | Available under | Survives                        |
|------|----------------------|-----------------|---------------------------------|
| 1    | `partuuid`           | GPT             | reordering, re-cabling, relabel |
| 2    | `partlabel`          | GPT             | reordering, re-cabling          |
| 3    | `<disksig>-nn`       | MBR             | reordering                      |
| 4    | positional `block:ata:0p1` | all             | nothing but a stable topology   |

Rank 3 is not implemented: no descriptor carries the MBR disk signature, so no
rule can match it. It would be degenerate under vvfat, which hardcodes the
signature `0xBE1AFDFA` for every directory it serves, so that a second vvfat disk
would report `be1afdfa-01` exactly as the first does.

No shipped rule uses this ladder. `/boot` is selected by the partition the
firmware booted from (`ATTR{boot}=="1"`), and `/user` and the WFS volumes by the
identity of the filesystem on them, both on `SUBSYSTEM=="volume"`.

#### Wire protocol

- `BLOCK_IPC_IDENTIFY_REQ` takes `arg1 = buffer_id`: the descriptor is written
  into a buffer the **caller** acquired, lent to the backend with WRITE, and
  releases afterwards. `IDENTIFY_RESP` reports only `arg1 = bytes written`.
  This is the ownership model of `12-dma-transfers.md` — the client holds a
  transfer buffer's lifecycle and the server is a transient grantee — and it is
  not optional: a server that lends its own buffer can never free it, because
  release is owner-only, no hostcall transfers ownership, and nothing tells a
  server when a client has finished reading. It also means the descriptor is
  written fresh per call rather than read out of a snapshot the backend must
  never rewrite while lent.
- `BLOCK_IPC_IDENTIFY_REQ` arg0 is the device's **class instance** rather
  than a unit, which follows from the instance being opaque: several instances
  may share one endpoint (an ATA controller registers one per drive), and the
  instance is the only name a client that found the provider by class actually
  holds. The backend computed those fingerprints itself and maps one back to its
  own device; arg0 = 0 means "the only device you serve".
- `DEVMGR_PUBLISH_BLOCK_DEVICE` carries a descriptor in a buffer the **driver**
  owns and lends READ to device-manager. Same rule, other direction: the driver
  is the client of device-manager there. It is held for the process lifetime
  because a publish is fire-and-forget and carries no acknowledgement that would
  say when the record has been consumed.
- The device's canonical id reaches the filesystem driver as `id=` in its
  startup arguments, so the string has exactly one producer. A driver that
  rebuilt it from `driver=` and `unit=` would be a second place free to disagree
  with the publisher, and a disagreement leaves the filesystem waiting forever on
  an instance nobody registered.
- A borrow is held per **context**, not per endpoint: the kernel resolves the
  grantee endpoint to its owning process and allows one active borrow per object
  per process. This is why a server-lent buffer needs per-client bookkeeping that
  cannot be made correct, and why the client-owned shape above needs none —
  `18-filesystem-stack.md` already records the same trap for the FS path
  ("re-granting per chunk would hit `ALREADY_BORROWED`"). `09-process-and-ipc.md`
  additionally notes that the one-borrow-per-context restriction is a known
  limitation to remove, not the architectural rule.
- The mount path reaches the filesystem driver as `mount=`, beside `id=`. There
  is no opcode to ask the device manager where a device mounts.

---

### 2. The Partition Manager — implemented

A single system-wide service, written in Zig, spawned once by a bootstrap
rule in the initfs (`scripts/initfs/devmgr/rules/default.<arch>.rules`) that names
no disk:

```
SUBSYSTEM=="boot", RUN+="system/drivers/partition_manager.wap"
```

It subscribes to the `block` service class, and for each disk that appears:
reads the table, and either publishes partitions or gets out of the way. It
tracks up to 4 disks and publishes up to 16 partitions across them.

#### Discovery: subscribe, then enumerate

`subscribeClass("block")` runs FIRST and `lookupClass("block")` second. That
order is what leaves no gap — a disk registering between the two fires an event
already waiting when the loop starts, where subscribing afterwards would lose it
silently. The two overlapping costs nothing: an arrival naming an instance
already in the disk table is dropped.

Enumerating alone is not enough. It answers "which
disks exist now", and a driver that registers later is then invisible for the
rest of the boot, table and all. virtio-blk is exactly that driver: it negotiates
a PCI device, claims an MSI-X vector and sets up a virtqueue before publishing,
and lands well after the partition manager reports ready. ATA does not, which is
the only reason the shipped boot image looked unaffected —
`tests/test_partition_manager_disk_arrival.py` attaches a GPT-partitioned virtio
disk and is the regression guard.

Two arrivals are dropped rather than probed:

- **Our own endpoint.** Every partition published here registers under the same
  `block` class, so our registrations come back to us. Probing one would send
  `IDENTIFY` to ourselves and then block waiting for a reply only our own message
  loop could produce, wedging the process. The registry notifies every
  subscriber, the registrant included; it does not exempt the publisher.
- **An instance already in the disk table**, which is what makes the
  subscribe/enumerate overlap harmless.

A probe is synchronous — nothing can be published before the disk is described
and its table read — so it runs on the ROOT task, not in the handler that
received the arrival: a handler that blocks stalls the loop it was dispatched
from. The handler queues the arrival and settles the root's wake promise. Because
a stackless task resumes from the top, the root drains the queue BEFORE awaiting,
which is what makes it a loop rather than a one-shot.

A probe blocks this whole process, forwarding included, so it may wait on the
disk being probed and on nothing else. Registering each partition under the
`block` class is the exception it cannot make synchronously: the process manager
reads every module it spawns from its volume, through this process, and does not
answer a registration while such a read is outstanding. A probe that waited for
its registration therefore waited on a reply that waited on itself, until the
process manager's 15 s fs timeout broke the cycle. The registration goes out with
`driver.ClassRegister`, the reply is handled on the message loop, and the
partition is announced to the device manager only once it has taken.

The probe stages its request descriptor in its own transfer buffer, separate from
the one forwarded transfers use. Sharing it was safe only while probing happened
solely at bring-up: a backend reads a request descriptor when it reaches the
message, not when the message is sent, so a probe running alongside live traffic
could overwrite a client's request in that window.

#### Following a restarted disk driver

For a disk already probed, the class events follow its DRIVER, not the disk. A
supervised disk driver that ends comes back under the same instance — the
instance is derived from the disk's identity, not allocated — on a new
endpoint, and the disk's content did not change. So the disk is REBOUND rather
than probed again, and its partitions, and every mount on them, stay as they
are:

- **Its driver ends.** A `WASMOS_IPC_HANGUP` naming the driver's endpoint, or a
  REMOVE naming it, marks the disk as having no driver and opens its hold
  window. Every transfer forwarded to that driver is **held** — its descriptor
  stays staged in its slot, its downstream grant is dropped, and nothing is on
  the wire — and so is every transfer for one of its partitions that arrives
  while the window is open. Holding stalls nothing else: fs-manager never
  waits on the filesystem above (doc 18, "Deferred Replies"), so it serves the
  restarted driver's own module read meanwhile.
- **A new instance registers.** An ADD naming the disk's instance and another
  endpoint rebinds the disk to it: the new endpoint is lent the probe
  buffers, and every held transfer is resent there under a new request id,
  its request buffer lent to the new driver on the way and its zero-copy
  destination reborrowed to it. The client sees a
  delay, not an error; a transfer is idempotent per LBA, so resending one the
  ended driver had half done is safe. The table is not read again. A new
  instance found ended partway through the resend — before a resend, or by the
  submit of a FLUSH queued behind one that was answered — opens a new hold
  window: what was resent is held again, and the rest stays held, for the next
  successor.
- **The window closes first.** The window is `WASMOS_BLOCK_HOLD_MS` from the
  driver's end (`abi/constants.yaml`, `block_hold`), long enough for a restart
  on the supervisor's default policy. A disk whose driver is not back by then is
  taken to be gone: what it held is answered `WASMOS_ERR_BLOCK_DEV_GONE`, and so
  is every later transfer, at once, until a driver serves the disk again. The
  loop wakes on a timer only while something is held, and the window is also
  checked after every message.
- **A request arrives before either event.** Each forwarded transfer first
  registers an `ipc_peer_await` on the driver's endpoint; a refusal with
  `NOENT` means the driver ended and its hangup is still queued, so the disk is
  marked gone then, and nothing is sent to an endpoint id another process may
  own next.

The backends lent the probe buffers are a table (`backends.zig`, shared with
the volume manager, which lends its request buffers through it) that FORGETS a
backend when it ends; forgetting one also unborrows the lends of in-flight
chunks made to it (see "Proxy behaviour"). Grants are per process
and the kernel revokes an ended process's borrows itself; a table that
remembered every endpoint it had lent to filled after a few restarts, and the
next instance was never lent the buffers its requests are read from.

A disk whose driver is gone for good is not retired. Retiring a disk means
unregistering the partitions published from it and telling the device manager
they are gone, and nothing yet says a driver will not come back — a supervised
unit that gave up, or a driver that unregisters without ending. Its partitions
stay published and, once the hold window has closed, fail every transfer with
`WASMOS_ERR_BLOCK_DEV_GONE`. The
retirement machinery itself exists (below); what is missing is the event that
should drive it, which [Device Lifecycle](43-device-lifecycle.md) proposes as
the record's removal (#721).

#### Rescanning a table

`PARTITION_IPC_RESCAN_REQ` re-reads one disk's table and reconciles the
partitions published for it against what the table now says. `partprobe
<disk-id>` sends it; no utility in the tree writes a partition table. arg0 is the
disk's `block` class instance, and the reply (`PARTITION_IPC_RESP`) carries the
partitions on the disk in arg1 and the ones it could not reconcile in arg2.
Without it a
table rewritten from inside the guest leaves every partition device exactly as
it was at boot, because a disk's table is read once, when the disk arrives under
the `block` class.

A rescan is a DIFF, never a teardown and rebuild. The partitions of a disk are
live devices and a filesystem may be mounted on one, so:

- A partition whose extent is unchanged is left strictly alone. Re-registering
  its class would disturb a mount to restate what is already true. Its
  METADATA — label, type GUID, PARTUUID, MBR type — is restated if it changed,
  which moves no storage and so needs no gate.
- A partition whose extent MOVED keeps its identity. Its canonical id is built
  from the disk and the table slot, neither of which a resize moves, so its
  class instance — a fingerprint of that id — is still correct; only the
  descriptor is restated. Once it is, the volume manager is asked to re-probe the
  device (`VOLUME_IPC_RESCAN_REQ`), since what is on it may differ.
- A partition the table no longer holds is RETIRED.

A move and a retirement run through the SAME state machine, because they share
one precondition: neither may be applied to a partition a filesystem is mounted
on. A retirement makes the device unfindable while it is still being written to.
A move is less obvious and no safer — `handleTransfer` rebases every forwarded
request onto `lba_start` and clamps it to `lba_count`, so rewriting those under
a live mount sends its next write to a different part of the disk, and shrinking
the window invalidates allocations the filesystem believes it owns. Keeping the
class instance preserves the device's identity, not its storage mapping.

The diff matches on the table SLOT, because that is what the published device's
canonical id is built from. Two tables describing the same slot describe the
same device however much else about it changed; two describing different slots
never do, even if the extents coincide. The comparison lives in
`reconcile.zig`, separate from the driver and pure, so the cases that matter —
a slot that moved, a slot that vanished, a table that lost everything — are host
tests rather than disk images.

A retirement asks three peers in a FIXED order, and the order is the design.

FS-MANAGER goes first, and it is the only one that can refuse. It brokers every
mount in the system and its listing names each one's backing device by canonical
id (`FSMGR_IPC_QUERY_MOUNTS_REQ`), so its table is the authority. Nothing else
can answer the question: the device manager's `active_service` is never set, so
its inventory cannot (#345), and this driver cannot see a mount at
all. Any answer that is not a mount table — an error, an unusable length, a read
that fails — is "cannot tell", and "cannot tell" is treated exactly like "yes,
it is mounted". There is no answer here that means "no".

**The volume manager's CLAIM was tried here first, and is not sufficient.** That
is a measurement, not an argument. A CI run produced

    [volume-manager] prefix read failed on block:virtio-blk:40p1

so no volume record existed for that partition; `mount -t fat` on it succeeded
anyway, because mounting needs no volume; `fs_fat`'s claim had nothing to attach
to; and the retirement read "no volume" as "nothing holds it" and withdrew the
device out from under a live filesystem. A mount can exist without a volume, and
the claim only covers devices the volume manager managed to recognise a
filesystem on. It remains the right mechanism for `fsck` and `mkfs`, which ask a
different question — *may I write to this* — about a device they are about to
address directly.

Matching the id in the listing is to the END OF THE LINE, never a prefix.
Partition ids are built by appending a slot number, so `block:ata:0p1` is a
prefix of `block:ata:0p11`, and a prefix match fails in both directions:
refusing to retire a partition because a different one is mounted, or retiring a
mounted one because a shorter id appears in the text. `mounts.zig` holds the
parse, pure and host-tested for exactly that case.

fs-manager's endpoint is resolved ASYNCHRONOUSLY, on the first change that needs
one. Not at bring-up, because this driver is an initfs payload spawned ahead of
it; and not with the blocking lookup helper, which is for bring-up only — a
running driver that blocks on the process manager cannot dispatch partition I/O
meanwhile, and the process manager reads the executables it spawns through a
filesystem that may be mounted on a partition this driver serves.

Every reply is matched on its SENDER as well as its request id. A request id is
a sequential number another process can guess, and a forged mount listing
would otherwise walk a partition straight past the check that protects a live
mount. This is the same distinction the IPC layer draws and does not close for
you: it authenticates an endpoint's OWNER, never its AUTHORITY.

Mount checks run ONE at a time. The whole listing comes back at offset 0 of one
buffer, so two in flight would both read whichever answer landed last — and a
disk whose table was wiped retires every partition it had, which is not a rare
case. The queue drains as each change leaves the mount stage; nothing polls it.

A mount check has a deadline, because its answer can be lost. fs-manager
answers the partition manager with one send, refused when the reply endpoint is
full (doc 33, "Deadlock freedom on the channel path"), and that endpoint is not
private: any process may send to any message endpoint, and endpoint ids are
small numbers (doc 09). A check unanswered after `MOUNTCHECK_WAIT_MS` (5 s) is
asked again under a new request id, so a late answer to the earlier ask matches
no change and is dropped; after `MOUNTCHECK_ASKS` (3) asks, 15 s in all, the
change is refused as "cannot tell". The wait is long enough for a fs-manager
busy retrying a reply to the process manager on a loaded emulator, so a late
answer does not refuse a correct change. A process that keeps the reply
endpoint full still gets every change refused, each after the full 15 s; a
reserved reply from fs-manager would close that (#1087). fs-manager's end refuses it at once: every ask registers an
`ipc_peer_await` on fs-manager from the reply endpoint, so the hangup is owed
there, and fs-manager is then resolved again by name for the next change. A
send fs-manager's queue refuses, past the driver library's bounded retry, also
refuses the change at once.

The DEVICE MANAGER goes second (`DEVMGR_UNPUBLISH_BLOCK_DEVICE`) and the CLASS
REGISTRY last (`SVC_IPC_UNREGISTER_CLASS_REQ`). Unregistering the class before
the inventory would leave a device that cannot be found but is still listed,
with the rule engine matching on an entry nothing serves.

`DEVMGR_NO_SUCH_RECORD` is not a refusal at that second stage: it is what an
inventory says about a device it already dropped, which is precisely the state a
previous retirement left behind if its class unregister failed afterwards.
Reading it as failure would make that split permanent — every retry would stop
at the inventory and never reach the registration still outstanding.

A refusal at any stage leaves the partition exactly as it was, and is counted in
the reply rather than failing the rescan: the other partitions of the disk were
reconciled correctly. The count covers everything that did not take, including a
change that could not be started and an addition with no free slot, so a caller
is never told a table was reconciled when part of it was dropped.

Neither request is waited for. A service that blocked on a peer's answer could
not serve the requests that peer may need in order to produce it, so a
retirement is a state machine the message loop advances, and the rescan is
answered when its last retirement, and the registration of every partition it
added, has settled. A refused registration counts as unreconciled, like a
refused retirement. That is why
`PARTITION_IPC_RESP` is deferred by several round trips, and why the guest-side
class-register and class-unregister wrappers (`driver.ClassRegister`,
`driver.ClassRetire`) are asynchronous where every other wrapper in that file is
not.

An UNREADABLE table and an ABSENT one are held apart, and the distinction is
load-bearing here in a way it is not for a first probe. A probe that cannot read
a disk publishes nothing and has lost nothing. A rescan that read the same
answer as "no table" would retire every partition of a live disk because one
transfer failed, so it refuses to act and reports `READ_FAILED`.

#### One endpoint, not a fan-out

An earlier revision of this section gave the service one endpoint per disk
downstream and one per published partition upstream. Both halves of that
reasoning are now obsolete, and the design collapsed to a SINGLE endpoint:

- Downstream needed per-disk endpoints because `ata_assign_unit_for_source`
  resolved the drive from the sender. The ATA driver no longer binds a client
  endpoint to a drive at all.
- Upstream needed per-partition endpoints because a transfer request could not
  say which device it meant, so the endpoint it arrived on had to be the
  selector. `wasmos_block_request_t` names its `target`.

So every partition is served on the one endpoint the async runtime owns, every
disk is reached from it, and the target field does the work an endpoint used to
do. The `IPC_ENDPOINT_PER_CONTEXT_MAX` budget stops being a consideration.

This is worth recording rather than quietly rewriting: the fan-out was a real
design forced by two limitations, and removing the limitations removed the
design. A reader who finds per-endpoint bookkeeping in a block server should
suspect the same thing.

#### Probe chain

Per disk, in order:

1. **GPT** — LBA 1 begins `EFI PART`, the header CRC32 validates over
   `header_size` bytes with the CRC field zeroed, and the entry-array CRC32
   validates over `num_entries × entry_size` bytes. An entry is 128 to 512
   bytes and a table holds at most 512 of them. The backup header at
   `alternate_lba` is not tried when the primary fails (Open Items).
2. **MBR** — LBA 0 ends `0x55AA`. Four 16-byte entries at 0x1BE, slots 1–4, type
   byte 0 meaning empty. A `0xEE` protective entry means the disk claims GPT: if
   step 1 already failed, refuse the disk rather than treating the protective
   entry as a real partition. Extended partitions (`0x05`/`0x0F`) are not
   followed: the container is published as one partition and the logical
   partitions inside it are not.
3. **No table** — publish nothing. The raw disk's own class instance already
   exists and the volume manager publishes a volume for it. This is what makes
   partition tables optional and keeps a raw-superblock disk working untouched.

The entry array can reach 128 × 128 bytes = 32 sectors, more than the one-sector
probe buffer holds. CRC32 accumulates across chunks, so the array is streamed:
the CRC is computed over the whole array while only the first
`MAX_PARTITIONS` (32, `partition_table.zig`) usable entries are retained. Validation is never
narrowed to the part that happened to fit.

Partitions are numbered by **table slot, not discovery order**. A GPT entry
array routinely has gaps, so a disk with entries in slots 1 and 3 yields `p1` and
`p3` with no `p2`, and deleting a neighbour never renumbers the survivors. This
is the same derived-not-allocated invariant `abi/constants.yaml` argues for one
level up.

Sector size is fixed at 512 with a `TODO` for 4Kn. Consumers read
`sector_bytes` from the descriptor rather than assuming, so lifting it later does
not become a second flag day.

#### Filesystem probe

The partition manager recognises no filesystem and publishes
`fs_type = FS_TYPE_UNKNOWN`. The volume manager reads each partition device's
prefix and publishes what it finds as a volume
([Volume Manager](37-volume-manager.md) §3).

The type GUID is no substitute for that. The ESP GUID `C12A7328-…` implies FAT,
but Microsoft Basic Data `EBD0A0A2-…` — what a plain FAT partition usually
carries — implies nothing.

#### Proxy behaviour

For each partition the manager serves the full block contract:

- `BLOCK_IPC_IDENTIFY_REQ` — answered from its own descriptor. Not forwarded;
  the reported capacity is the *partition's*, not the disk's.
- `BLOCK_IPC_READ_REQ` / `WRITE_REQ` — `lba` becomes `lba + lba_start`, and the
  destination is carried across by reborrowing it. The manager resolves the
  grant the CLIENT made it with `xfer_buffer_lent_borrow(dst_buffer_id,
  client's context, right)` (WRITE on a read, READ on a write), refusing with
  `block_dev.NOT_LENT` when there is none and with `block_dev.DESTINATION_KIND`
  for any kind but `BLOCK_DST_XFER_BUFFER`. `xfer_buffer_reborrow` then
  sub-grants that borrow to the downstream driver's endpoint, narrowed to the
  transfer's direction (rights ⊆ its own). The request carries the downstream
  borrow id with the buffer id unchanged, and `xfer_buffer_unborrow` releases
  it when the reply arrives, cascade-revoking the chain.

  The reborrow is not optional and is not an optimisation. A borrow is held per
  CONTEXT, so forwarding the client's own `dst_borrow_id` hands the disk a handle
  nothing resolves for it: its DMA is refused, its staged fallback writes into a
  buffer it may not touch and is refused too, and the client sees fs.IO. Nor is
  the client's `dst_borrow_id` what is reborrowed: it is a number the client
  wrote, and another client's grant to this manager is one such number.

  A client lends a destination to the endpoint it sends to and to nothing else
  beneath it. A borrower holds one borrow per object, so a disk that already
  held its own grant of a client's buffer refuses the manager's reborrow of it
  (`ALREADY_BORROWED`); the volume manager therefore lends its prefix buffer to
  one device for one read.

  The proxy costs one IPC round trip, not a copy.
- `BLOCK_IPC_FLUSH_REQ` — forwarded to the disk with no address, naming the disk
  as its target.
- **Any other request is dropped without a reply** (`onMessage`). A
  filesystem on a partition sends every block request through the manager, so
  a block opcode added to the protocol must also be added to this dispatch, or
  a backend that sends it on a partition waits for an answer that never comes.
- **Bounds clamp** — a request that starts at or past `lba_count`, or moves no
  sectors, is refused with `WASMOS_ERR_BLOCK_DEV_BAD_REQUEST`. One that starts
  inside the partition and runs past its end is shortened to the end, and the
  reply reports the sectors moved. No request reaches a sector outside
  `[lba_start, lba_start + lba_count)`. This is the containment the design exists
  for: a filesystem driver reaches its partition and nothing else.

In-flight requests live in a table (`inflight.zig`) mapping `(upstream
endpoint, upstream request id)` to the downstream request id. It has no
capacity of its own: it grows on demand (doc 35, obligation 1), and memory —
the manager's heap, or the kernel's transfer-buffer memory — is the only bound.
A transfer that finds it unable to grow is answered, never dropped — a dropped
reply strands a peer that has no timeout: `WASMOS_ERR_BLOCK_DEV_NO_MEMORY` when
the manager's heap is exhausted, the kernel's own `xfer_buffer` code when a
buffer is refused.

Each table entry also owns a descriptor slot in a downstream request buffer
(`req_buffer`, `req_offset`), and a forwarded transfer stages its rewritten
request there and sends that buffer and offset in `arg0`/`arg1`. A backend
reads a request descriptor when it reaches the message, not when the message is
sent, so a descriptor must stay untouched until its reply arrives, or, while
the transfer is held across a driver restart, until it is resent and answered.
A single shared slot let the next forwarded transfer overwrite it: with `/boot`
and `/user` both partitions, `/boot`'s FAT read was served from `/user`'s disk
into its one-sector cache, and every later `/boot` lookup failed against that
cached sector.

The table is a list of chunks, each one request buffer of one transfer-buffer
page and the entries whose slots lie in it, one `wasmos_block_request_t`
stride apart. When every entry is in use the manager adds a chunk. Every chunk
is the same size, so growth never needs a larger contiguous buffer than one page
(a transfer buffer is one contiguous allocation, doc 12), and the number of
chunks has no bound. A chunk whose last entry is released is freed — its buffer
released, which revokes every lend of it, and its entries returned — unless it
is the only empty chunk, which is kept as a spare; so the table follows the
transfers outstanding now and its walks stay proportional to them. A chunk is
never moved: an entry's address and slot stay fixed for as long as it is in
use, so staging one transfer never alters the bytes another live or held
transfer's message points at, and a slot passes to another transfer only once
its own is released. Freeing a chunk is safe because the manager keeps no
reference to an entry that is not in use.

A chunk's buffer is lent where it is needed: before each send, `forward` makes
sure the slot's chunk is lent READ to the backend it sends to, and lends it then
if it is not. The kernel allows one borrow of an object per borrowing context
(doc 12), so each chunk records its lends by the context owning the backend's
endpoint (`ipc_endpoint_owner`), with the endpoint and borrow id, and is lent
once per backend process however many of its endpoints transfers go to. A lend
the kernel refuses is not recorded; the transfer that needed it is answered with
the kernel's code, and the next transfer to that backend lends again. When the
manager stops serving an endpoint — its process ended, or the last disk it
served lost it — the lends made through it are dropped. One whose context still
owns the endpoint is unborrowed first: that process lives on (a disk instance
REMOVEd without the process ending), its borrow is live, and the ADD that
follows lends afresh rather than being refused `ALREADY_BORROWED`. One whose
context no longer owns it is dropped without an unborrow: the kernel releases an
ending process's endpoints before it revokes its borrows (`process.c`), so that
borrow is revoked or being revoked. An unborrow can only ever name a borrow this
manager lent — the kernel lets only the grantor unborrow — and a process ending
between the ownership check and the unborrow leaves an inactive id, answered
`INACTIVE_BORROW`. An unborrow the kernel refuses leaves the borrow active
(doc 12: `DMA_MAPPED` while a mapping on it, or downstream of it, is live), so
its record stays: the next transfer to that process uses the lend rather than
being refused `ALREADY_BORROWED`, and the process's end, or the chunk's
release, ends it.

**The client pays.** The table is shared by every client of every partition,
and nothing in it is sized per client; one client still cannot take it over
(doc 35, obligation 4: the neighbour still works), because its entries are
paid for with what it owns:

- A READ or WRITE naming a transfer buffer on which the same client already has
  a READ or WRITE outstanding — in flight, or held for a restarting driver — is
  refused `WASMOS_ERR_BLOCK_DEV_BUSY`, final, and nothing is forwarded. The
  refusal is this manager's choice, not a kernel rule: a relay may forward
  several requests naming one object to the same downstream process under one
  shared, counted reborrow (doc 12, "Rights"), but this manager reborrows per
  request, so it forwards one transfer per buffer, and that is what bounds a
  client by the buffers it owns: one entry per buffer. The kernel does not yet bound how many transfer
  buffers one context may acquire (#1288); until it does, the transfer-buffer
  memory is what bounds a client that keeps acquiring them.
- A FLUSH never joins one already on the wire: that one covers only what
  completed before it was sent. A FLUSH arriving while none of the client's is
  outstanding for that disk is forwarded. One arriving while the client's FLUSH
  for the disk is in flight is **queued** — staged in its own entry, not sent —
  and forwarded when the in-flight one completes. A FLUSH arriving while one is
  queued, or while the client's FLUSH is held for a restarting driver, joins it
  (neither has been submitted yet) and is answered by its completion. A FLUSH
  from an endpoint that already waits on that unsent FLUSH — as its sender or
  as a joiner — is refused `BUSY`: the FLUSH it waits on has not been submitted,
  so its completion covers every write completed before the repeat, and the
  repeat would add nothing. A repeat while the endpoint's only FLUSH is in
  flight is queued, or joins the queued one, since the in-flight one does not
  cover it. So a client holds at most two FLUSH entries per disk, each endpoint
  waits on at most two FLUSHes per disk (one in flight, one queued), and a
  context's endpoints are bounded by the kernel (`IPC_ENDPOINT_PER_CONTEXT_MAX`);
  every FLUSH is answered only by a flush submitted after it arrived. Every
  recipient of an entry — its client and every FLUSH that joined it — is
  answered exactly once, by the same path, whether the entry succeeds, fails, is
  refused on a resend, or ends with its hold window; the queued FLUSH behind it
  is submitted then.

"The same client" is the context owning the sender's endpoint, as the kernel
answers it, the identity the lend check of the destination uses; never an id
the client wrote. A sender whose endpoint the kernel names no owner for is
answered the kernel's own code. Every in-tree block client keeps one transfer
outstanding at a time (fs-fat and fs-wfs per mount, the volume manager's prefix
read, `blkinfo`, `fsck_wfs`, `mkfs_wfs`), so none is refused by this.

**Release by owner.** Each transfer registers the client's end with the kernel
(`ipc_peer_await`, one record per endpoint pair) before it is admitted. A
client whose endpoint has no live owner (`NOENT`) has ended, and its request is
dropped unanswered; any other refusal (`FULL`, `DENIED`, `INVAL`) refuses the
transfer with the kernel's code, since nothing would release what it left.
The hangup names the context that ended (`arg1`, doc 09 "Peer Hangup"), and the
first one releases what every endpoint of that context left outstanding (doc
35, obligation 5): an entry held or queued is freed unanswered, since nothing of
it is downstream; an entry on the wire is orphaned, and its reply frees it and
answers nobody; every join is dropped. A FLUSH joins and queues behind only its
own client's FLUSHes, so no FLUSH of another client is left waiting on one
that was freed. Its later hangups find nothing. No answer is sent to an
endpoint id another process may own next.

The manager is an **async service** (`entry = "async_initialize"`), not a
drain-and-select loop: the runner polls only when the root task parks, so there
is no coroutine per request.

#### Why it is a driver and not a service

It reads like a service — it touches no hardware, mediates between others, and is
called a manager. It ships as `kind = "driver"` in `src/drivers/` anyway, and the
reason is not naming.

`kind` sets the scheduler band: `SCHED_PRIO_DRIVER` is 1, `SCHED_PRIO_SERVICE`
is 2, and lower is higher (`src/kernel/include/sched.h`). The partition manager
sits IN the block I/O path — every filesystem read becomes fs-driver → partition
manager → block driver. `fs_fat` is a driver, so a service-band proxy underneath
it would put a priority inversion in the middle of the storage path, which is
precisely what the bands exist to prevent.

`fs_fat` also settles the "touches no hardware" objection by precedent: it
touches none either, reaches its disk over IPC, serves clients, and is a driver
because of where it sits rather than what it drives.

Publishing virtual devices points the same way. It registers `block` class
instances, and a consumer cannot tell one of its partitions from a real disk —
that is the whole design. Something that registers as a block provider belongs in
the band block providers run in.

#### Zig surface

`src/libc/zig/driver.zig` already covers `ipc_create_endpoint`, the select set,
transfer-buffer acquire/read/write/borrow/release, and `registerService` with a
class and instance. The partition manager relies on three further wrappers, ports
of the C forms in `src/libc/include/wasmos/ipc.h`:

- `lookupClass` — `SVC_IPC_LOOKUP_CLASS_REQ`, class name in, entry array out
  over a transfer buffer.
- `subscribeClass` — `SVC_IPC_SUBSCRIBE_CLASS_REQ`, so a disk appearing later
  is picked up without polling.
- `bufferReborrow` / `bufferUnborrow`, over the generated externs in
  `abi/generated/zig/wasmos_imports.zig`.

Build wiring follows `src/drivers/block/virtio_blk/BUILD.py`: `guest(..., lang="zig")`
(`scripts/buildgen/wasmos_rules.py`) with the coroutine runtime, `service_async_entry_wasm.c` and the generated ABI
staged flat. The manifest holds `ipc.basic`, `svc.class` (to claim `block`
instances) and `inventory.storage` (to publish and retire partitions in the
device manager's inventory), and no hardware capabilities at all — the manager touches no device, only IPC.

It is an INITFS payload, spawned from the bootstrap rules by relative path
(`RUN+="system/drivers/partition_manager.wap"`), and it is not staged on the ESP
at all. It has to be: `/boot` is mounted from a volume, and a manager spawned
from the system rules — which load off `/wasmos` — could never publish the thing that
selects `/boot`. That is the bootstrap circle, and initfs is what breaks it.

Being spawned ahead of every disk driver makes the class subscription the ONLY
discovery path rather than a supplement: its startup sweep runs before ATA has
registered anything and finds nothing, and every disk on the system is probed as
its driver publishes it. The subscription was already required for a driver that
had not probed yet; it now carries the whole load.

This puts Zig on the critical build path: `scripts/system/BUILD.py` derives the
initfs payload list from every `source =` line in `scripts/initfs.<arch>.toml` and
makes each payload an input of `initfs.img`, so a Zig artifact there
makes the boot image unbuildable without a Zig toolchain. That costs nothing in
practice — the native gfx-compositor and font-service are Zig, so no
configuration builds without one.

---

### 3. Mount Policy

The shipped rules mount volumes, not partitions
([Volume Manager](37-volume-manager.md) §4). The partition matchers below are
implemented in `device_manager_rules.c` (`SUBSYSTEM=="partition"`), and a rule may
use them where the partition itself, not the filesystem on it, is what identifies
the storage.

Rules match descriptor fields, so a matchable attribute is a struct field plus a
parser row rather than an ABI change:

```
SUBSYSTEM=="partition", ATTR{partlabel}=="user",  ENV{MOUNT}="/user", ENV{FSTYPE}="fat"
SUBSYSTEM=="partition", ATTR{partuuid}=="a1b2…",  ENV{MOUNT}="/data", ENV{FSTYPE}="fat"
SUBSYSTEM=="partition", ATTR{type}=="C12A7328-…", ENV{MOUNT}="/esp",  ENV{FSTYPE}="fat"
SUBSYSTEM=="partition", ATTR{name}=="block:ata:0p1", ENV{MOUNT}="/esp", ENV{FSTYPE}="fat"
```

`DRIVER`, `ATTR{unit}` and `ATTR{scheme}` narrow a partition rule as well.
`ATTR{fstype}` is accepted but matches only `unknown`, because no block publisher
sets the field. A `SUBSYSTEM=="block"` rule matches whole disks only, and the
parser refuses one that carries a partition matcher.

Proposed: a GPT partition whose label is a path supplies its own mount point,
with `ENV{MOUNT}` as the fallback for tables that carry no label — which is every
MBR table.

Three details fixed at design time because they are silent-failure shaped:

- **GUID byte order.** GPT stores type and partition GUIDs mixed-endian — the
  first three fields little-endian, Microsoft style — so the on-disk bytes are
  not textual order. The descriptor keeps raw bytes exactly as read and the rule
  *parser* converts canonical text into the same layout at load time. Matching is
  then a 16-byte `memcmp`. Getting this wrong yields rules that parse cleanly
  and never match.
- **Operators.** Exact compare (`==`) only. No globbing: labels and UUIDs are
  exact things, an omitted attribute already means "don't care", and a pattern
  engine is easy to add later and hard to remove.
- **Capacity.** `DEVMGR_RULE_TEXT_CAP` is 16384 bytes, with 8 block, partition
  and volume rules together (`BLOCK_FS_RULE_CAP`), 8 boot rules, 32 PCI rules and
  32 ACPI rules. The mount path of a block, partition or volume rule is at most 15
  characters.

The filesystem driver receives `id=` and `mount=` in its startup arguments and
mounts at its partition's LBA 0. It parses no partition table.

---

### Implementation Phases

The phases record how the design was built.

#### Phase 1 — Descriptor and opaque instance (done)

The descriptor, the fingerprint, the `partition_scheme` / `fs_type` /
`block_descriptor` constant groups and the `block_dev` descriptor error codes;
both block backends publish and serve descriptors. No partitions involved.

Two things the plan did not anticipate, both recorded above: `IDENTIFY_REQ` arg0
had to become the class instance rather than a unit, and a descriptor borrow is
per-context rather than per-endpoint.

#### Phase 2 — The partition manager (done)

- `src/drivers/block/partition/` — Zig driver, `linker.metadata`, `BUILD.py`; an
  initfs payload spawned from the bootstrap rules.
- Pure Zig table parser: GPT with CRC32, MBR, UTF-16LE → UTF-8, raw mixed-endian
  GUIDs.
- Proxy with offset, clamp and reborrow, on one endpoint.
- `driver.zig`: `lookupClass`, `subscribeClass`, reborrow/unborrow wrappers.

#### Phase 3 — Mount policy (done, on volumes)

- `device_manager_rules.c`: `SUBSYSTEM=="partition"` and `=="volume"`, string
  attributes, GUID text parsing.
- `device_manager.c`: a matching rule drives the mount, with the device id and the
  mount path passed as startup arguments.
- `/user` is a GPT image built by `scripts/make_gpt_image.py`, so a GPT is on the
  boot path rather than only in a test fixture.
- `/boot` mounts from the volume the firmware booted, which the partition and
  volume managers can publish because both run from the initfs
  ([Volume Manager](37-volume-manager.md) §10).

---

### Testing

Per `skills/wasmos-regression-test` and `skills/wasmos-integration-test`.

**Host unit** (`tests/unit/`, registered in the unit-test target):

- GPT: valid header; bad header CRC; bad entry-array CRC; `header_size` outside `[92, sector_size]`; zero-type entries
  skipped; slot gaps preserved; entry count above the cap still CRC-validated
  over the full array.
- MBR: valid table; missing `0x55AA`; protective `0xEE`; empty slots; the active
  flag.
- GUID text ↔ mixed-endian bytes round trip; UTF-16LE label → UTF-8.
- FNV-1a fingerprint stability and cross-language agreement.
- Rule parsing (`test_device_manager_block_rules.c`): string attributes, GUID
  normalisation, refused combinations.
- Descriptor size and field offsets (`test_block_descriptor.c`).
- The rescan diff (`reconcile.zig`): a slot whose extent moved or grew is an
  UPDATE and not a keep; two slots that swapped extents are both updates, which
  a diff comparing extents without slots would call no change at all; a slot
  missing from the new table is orphaned even when a surviving slot occupies
  exactly where it was; an extent that would overflow a naive `start + count`
  does not fit.

The parser is a pure Zig module with `test` blocks, run via `zig test` in the
unit-test target. CI installs Zig for both workflows, so this is covered there;
a local machine without Zig loses that coverage, and the target is gated the same
way the virtio-blk build already is.

**Integration** (`tests/`, each file assigned to exactly one battery in
`tests/batteries.json`):

- A GPT image attached as virtio-blk, which registers after the partition manager
  is up (`test_partition_manager_disk_arrival.py`): its partitions are published,
  and a mount on one survives a restart of its disk driver.
- Volumes on MBR and GPT partitions and on a disk with no table, `/boot` from the
  volume the firmware named, and no mount rule naming a disk
  (`test_volume_manager.py`).
- The rescan (`test_partition_rescan.py`): a table destroyed under a live mount
  is refused and the partition stays in the inventory; unmounting and rescanning
  again retires it from BOTH the inventory and the `block` class; a rescan of a
  disk whose table did not change publishes nothing, which is asserted as the
  absence of a publish line because a count of devices cannot tell a
  reconciliation from a republish.

---

### Open Items

- The backup GPT header is not read. A disk whose primary header or entry array is
  damaged publishes no partitions, although its second copy may be intact.
- ATA reaches 128 GiB (28-bit commands) and virtio-blk 32-bit LBAs, whatever
  capacity the descriptor reports.
- The MBR disk signature is not carried in the descriptor (identity rank 3).
- A partition label does not supply a mount path (§3).
- No integration test covers the bounds clamp.
- Extended MBR partitions are not followed.
- 4Kn sector sizes are not supported; `sector_bytes` exists so consumers do not
  need changing when they are.
- Whether the ESP itself should stop being vvfat. It would remove MBR support
  entirely, at the cost of the instant-rebuild ergonomics that a `fat:`
  directory drive gives across every QEMU target.
- A retirement whose reply never arrives strands its `Retire` slot and the
  rescan waiting on it, because the slot is released only by a reply and this
  driver has no timer to expire one on. The partition can then never be retired,
  and the caller waits forever.
- A disk whose driver is gone for good keeps its partitions published, failing
  every transfer, rather than being retired.
- A late probe blocks the process for its duration, because a probe is
  synchronous and forwarding is not. Bounded (one IDENTIFY plus 34
  sector reads for the conventional 128-entry GPT), but a disk arriving under load pauses transfers on the disks
  already published. Driving the probe over the loop's `IpcFuture` removes it.
