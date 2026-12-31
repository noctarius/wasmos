## Volume Manager

> **Documentation status: Implemented reference.** The recognisers, the `volume`
> class and its descriptor, the suppression rule, the claim, and mount policy on
> volumes are implemented: `/boot`, `/user`, `/wfs`, `/vwfs` and `/games` mount
> from `SUBSYSTEM=="volume"` rules that name no disk, unit, backend, partition or
> transport. Retiring a volume (§6) and volumes that span partitions (§11) are not
> implemented.

**Sources**: `src/services/volume_manager/`, `src/drivers/block/partition/`,
`src/services/device_manager/device_manager.c` and `device_manager_rules.c`,
`src/drivers/fs/fat/`, `src/drivers/fs/wfs/`, `src/utils/fsck_wfs/`,
`src/utils/mkfs_wfs/`, `src/utils/volinfo/`, `abi/constants.yaml`,
`abi/opcodes.yaml`, the devmgr rule files.

**Related**: `architecture/36-partition-manager-and-block-identity.md` (block
descriptors, the partition manager), `architecture/18-filesystem-stack.md`
(mount namespace), `architecture/16-device-manager-and-bus-enumeration.md` (rule
engine and spawn).

---

## 1. What a volume is

A **volume** is a thing with a filesystem on it. A raw formatted disk is one; a
formatted partition is one; several partitions welded together would be one.
Above this layer, partition-ness is not visible.

The block layer answers "what storage exists". It does not answer "what can be
mounted", and those differ in both directions: a partition table entry may hold
no filesystem, and a disk with no partition table may hold one. The `block` class
therefore cannot be what mount policy matches on without that policy naming
disks and units, which is what it is trying to stop doing.

The volume manager owns the gap. It consumes the `block` class and publishes a
`volume` class whose instances carry what a mount decision actually needs (§8 has
the struct):

```
volume {
  fs_type          FS_TYPE_*, from a recogniser
  label            the volume's own name, when its format carries one
  uuid             the volume's identity, when its format carries one
  backing device   the `block` class instance underneath
  lba_start        window within that device
  lba_count
  claimed          a filesystem service holds it
}
```

## 2. Why not the layers that already exist

**Not the partition manager.** Its job is partition tables. Filesystem
recognition placed there makes every new filesystem edit a component that should
know only about GPT and MBR, and it still cannot describe a disk with no table,
because the partition manager publishes nothing for one. A recogniser written
there does work -- it is a dozen lines and the component already reads raw
sectors -- which is what makes it the tempting wrong place.

**Not the filesystem drivers.** They are spawned BY the rule that needs the
answer, so asking a filesystem to identify a volume requires it already running.
HelenOS can ask (`uspace/srv/volsrv/part.c` loops filesystem servers through
`vfs_fsprobe`, and `fat_fsprobe` in `uspace/srv/fs/fat/fat_ops.c` opens the
volume for real) only because its servers are resident. Ours are not.

**Not a mount utility.** `fs_type` is an INPUT to choosing a mount, not an
output of one: the rule engine matches `ATTR{fstype}` to decide which filesystem
driver to spawn. A probe that ran at mount time would produce the answer after
the decision it exists to inform. Neither Linux nor HelenOS probes at mount.

## 3. Recognisers

A **recogniser** identifies a format without that format's driver being present.
It reads a bounded prefix of a volume and answers `FS_TYPE_*`, a label and a
uuid; it does not mount, and it is not authoritative. The filesystem driver does
the real parse and is what refuses a volume a recogniser misread.

That split is what both reference systems use, from opposite directions:

- **Linux** keeps recognition in a library, `libblkid`, with `superblocks/` (one
  file per filesystem) beside `partitions/` (one per table format) — two
  concerns, one library. udev runs it at device-publish time as a builtin, and
  the resulting `ID_FS_TYPE` / `ID_FS_LABEL` / `ID_FS_UUID` are what
  `/dev/disk/by-label` and mount units match on. `mount -t auto` is a second
  consumer of the same library, not where the knowledge lives.
- **Windows** keeps a filesystem recogniser as a stub driver separate from the
  filesystem itself, so an unloaded filesystem can still be identified and then
  demand-loaded. Above it `volmgr` presents partitions and whole disks alike as
  volume objects, and `mountmgr` owns the namespace.

We follow Linux's shape, because a library needs no process to be resident and
our filesystem drivers are not.

A recogniser is a function in `src/services/volume_manager/`, given the first
4096 bytes of the device (`PREFIX_BYTES`):

| Format | File                 | Test                                                                     | Label                | UUID                      |
|--------|----------------------|--------------------------------------------------------------------------|----------------------|---------------------------|
| WFS    | `recognise_wfs.zig`  | magic `0x31534657` and version 1 in the superblock at byte 1024          | none                 | superblock `uuid`, 16 bytes |
| FAT    | `recognise_fat.zig`  | `0x55AA` at 510, jump `EB xx 90` or `E9`, plausible BPB geometry and media byte | boot-sector label, pad spaces trimmed | volume serial, 4 bytes |

Anything else is `FS_TYPE_UNKNOWN`.

Recogniser order is precedence and must be explicit: the `CHAIN` table in
`recognise.zig` tries WFS, then FAT. Specific formats come
before permissive ones — exFAT before FAT, as HelenOS's `fstab[]` orders them —
because a permissive recogniser that runs first claims volumes it should not.

## 4. Mount policy

With volumes published, a rule names what a volume IS rather than where it sits:

```
SUBSYSTEM=="volume", ATTR{fstype}=="wfs",     ENV{MOUNT}="/wfs",  ENV{FSTYPE}="wfs"
SUBSYSTEM=="volume", ATTR{uuid}=="49d6938d",  ENV{MOUNT}="/user", ENV{FSTYPE}="fat"
```

The first is the live `/wfs` rule without the uuid §4.1 adds, and the second is
the live `/user` rule. `ENV{FSTYPE}` has the device manager ask `fs_manager` to
mount that type; only the `/boot` rule names a driver with `RUN+=`
(doc 18, "Establishing a Mount"). The WFS volume has no partition table, so no
`SUBSYSTEM=="partition"` rule could match it.

A volume rule may match `ATTR{fstype}`, `ATTR{uuid}`, `ATTR{label}`, `ATTR{boot}`, `ATTR{system}`
and `ATTR{name}` (the volume's canonical id). A rule that uses a partition
matcher on a volume, or `ATTR{label}`, `ATTR{uuid}`, `ATTR{boot}` or `ATTR{system}` on a disk or
partition, is refused at load.

### 4.1 Identity: `ATTR{uuid}`

`ATTR{fstype}` alone selects a KIND of volume, and a rule fires once. Two volumes
of one format therefore make the rule's target depend on which was recognised
first. `ATTR{uuid}` is what removes that: it is the volume's own identity, and it
travels with the volume across disks and transports.

The live WFS rules are written this way, differing only in identity and path:

```
SUBSYSTEM=="volume", ATTR{fstype}=="wfs", ATTR{uuid}=="5746532d-7465-4573-742d-766f6c756d65", ENV{MOUNT}="/wfs", ENV{FSTYPE}="wfs"
SUBSYSTEM=="volume", ATTR{fstype}=="wfs", ATTR{uuid}=="5746532d-7669-7274-696f-2d766f6c3031", ENV{MOUNT}="/vwfs", ENV{FSTYPE}="wfs"
SUBSYSTEM=="volume", ATTR{fstype}=="wfs", ATTR{uuid}=="5746532d-6761-6d65-732d-766f6c756d65", ENV{MOUNT}="/games", ENV{FSTYPE}="wfs"
```

Nothing in the `/vwfs` rule says virtio. The first two are what show a transport is not part
of a volume's identity: swap the two images between controllers and each still
mounts at its own path.

**A volume uuid is not a GPT GUID.** It is whatever bytes the FILESYSTEM stores,
and the matcher takes them in on-disk order — WFS's sixteen opaque bytes as
`mkfs_wfs` writes and prints them, FAT's four-byte volume serial as the boot
sector stores it. `ATTR{partuuid}` and `ATTR{type}`, which match GPT's own
identifiers, keep GPT's mixed-endian field order; the two parsers are separate
because the byte orders genuinely differ. Reading a volume uuid through GUID order
reverses its first eight bytes, and the rule then parses cleanly and never
matches.

The width is the format's, one to sixteen bytes, zero-padded for comparison — so a
FAT serial is spelled at its own width (`ATTR{uuid}=="1a2b3c4d"`) rather than
padded out to a GUID by hand. There is no separate `ATTR{serial}`: a rule asks
"which volume", and every format answers with whatever identity it has.

Hyphens are presentation and may fall anywhere; case is ignored. The volume
manager logs each volume's uuid in the spelling a rule takes, because nothing else
on the system reports one — a FAT serial otherwise has to be read out of the boot
sector by hand. Note that DOS-lineage tools DISPLAY a FAT serial reversed
(`8D93-D649` for the bytes `49 d6 93 8d`), so the value to paste is the one in our
own log, not the one another system prints.

Identity is only as strong as the format makes it. A FAT serial is 32 bits with no
uniqueness guarantee, and `scripts/make_gpt_image.py` derives it from the label, so
it carries no more information than `ATTR{label}` does. Prefer a label where one
exists and the uuid where it does not — which is WFS's case, since WFS has no
label at all.

### 4.2 Labels

`ATTR{label}` is the FILESYSTEM's label and is deliberately not `ATTR{partlabel}`.
They differ in practice, not just in principle: the ESP carries no partition
label at all while its FAT boot sector says `QEMU VVFAT`, and
`scripts/make_gpt_image.py` writes the GPT name `user` beside a FAT volume label
`USER`. Matching the wrong one finds nothing, so the rule engine keeps them as
separate matchers and REFUSES a rule that uses one on the other's subsystem —
a rule that can never fire is rejected at load rather than dying silently.

**The empty value means opposite things for the two, and that is not an
inconsistency.** `ATTR{label}==""` selects the volumes whose filesystem label is
blank: a FAT volume may genuinely be named "", and the descriptor separates that
from a format carrying no label at all (`VOLUME_DESCRIPTOR_FLAG_HAS_LABEL`), so
the matcher has something to select. `ATTR{partlabel}==""` selects nothing and is
refused at load: an MBR partition has no name concept and a GPT entry may simply
be unnamed, and neither is "a partition named the empty string".
`ATTR{name}==""` is refused for the same reason, a canonical id never being
empty.

A matcher's presence is therefore tracked by a flag where the empty value is
meaningful, and by the first byte where it is not — `has_label` exists,
`has_partlabel` does not need to.

The filesystem driver is told about the BACKING BLOCK DEVICE, not the volume: a
driver mounts a block device, and the volume is what selected which one. It
receives that device's canonical id as `id=` and the path as `mount=`.

No volume rule names a disk, a unit, a backend or a table slot. Moving the image to
another controller, or putting it in a partition, does not change the rule. This
is what matching on the partition
(`architecture/36-partition-manager-and-block-identity.md` §3) cannot give, since
it requires the volume to BE a partition.

## 5. Exclusivity

The volume manager is the natural owner of "this volume is in use", because it
is the one component that knows both the volume and who mounted it. Two tools
need it:

- `fsck.wfs` must refuse a mounted volume. Checking one a filesystem is writing
  reports damage that is only a race. The block layer does not arbitrate between
  clients, because a request names its own target.
- `mkfs.wfs` must refuse one for the same reason, more sharply.

`claimed` on the volume, set when a filesystem service mounts it, is the flag
both consult.

**Implemented** for every filesystem driver that mounts a volume, and read by
`fsck.wfs` and `mkfs.wfs`. A driver
sends `VOLUME_IPC_CLAIM_REQ` the moment the mount completes — not once it is
ready, because a WFS mount replays a journal and that window is exactly when a
check would see a race — and releases at the start of shutdown, before the clean
mark is written, since a claim that outlives its holder makes the volume
permanently uncheckable. The claim is fire-and-forget: blocking a mount on an
advisory record would let it stall a boot.

`fs_fat` did not claim for a long time, and the omission was invisible because
the only consumer was `fsck.wfs`, which never looks at a FAT volume. It stopped
being invisible when a third consumer arrived: the partition manager asks
whether a claim is held before retiring a partition, and with FAT silent it
retired a partition out from under a live mount. The lesson is in the shape
rather than the fix — an advisory record is only as good as its least diligent
writer, and nothing fails loudly when one of them says nothing.

Both sides DERIVE the volume's class instance rather than exchanging it. A
volume's canonical id is `volume:` prefixed to its backing device's, so a driver
holding `id=block:ata:2` and a tool given `block:ata:2` reach the same
fingerprint independently, and no message carries a second spelling that could
disagree with the publisher.

The wire form is `VOLUME_IPC_CLAIM_REQ`: arg0 the volume's class instance, arg1
1 to claim and 0 to release, answered with `VOLUME_IPC_RESP`.

`fsck.wfs` distinguishes three answers, not two: claimed, not claimed, and
**cannot tell** — no volume manager running, or no volume covering that device.
The third is refused rather than waved through, because a check that proceeded
because it could not find an owner is exactly as dangerous as one that ignored
the owner it found. `--force` overrides any of them and says so in its output,
since findings taken past a live claim may be races rather than damage.

`mkfs.wfs` consults the same flag before its first
write. It accepts a device with no volume, which is its ordinary input, and
refuses only when the volume is claimed or no volume manager answers. This is the sharper half of the requirement: a check reporting damage is
recoverable, a format is not.

The partition manager was briefly a third consumer, asking a different question
— not "may I write to this device" but "may I take this device away" — and the
claim turned out not to be able to answer it. The two questions differ in what a
missing volume means. For `fsck` and `mkfs` the device is the one the user
named, and a device with no volume is simply one with nothing on it worth
protecting. For a retirement the device may be mounted ANYWAY: mounting needs no
volume, so a partition whose probe failed carries no record, reads as unheld,
and gets withdrawn under a live filesystem. That happened, in CI, and is why the
partition manager asks fs-manager instead
(`architecture/36-partition-manager-and-block-identity.md`).

The general shape is worth keeping in view. A claim is written by the party that
takes it and read by parties that have no other way to know, so it answers
"did someone announce they are using this" — never "is this in use". The two
coincide only while every user announces, and a volume that does not exist
cannot be announced about.

It RECORDS a claim; it does not enforce one. The volume manager is not in the
I/O path — unlike the partition manager, which proxies every transfer and can
therefore clamp it, a volume names a device a client then talks to directly. A
tool that does not ask is not stopped. That is the same cooperative arrangement
the mount namespace already runs on, and it is worth stating rather than
implying, because "the volume manager owns exclusivity" reads as enforcement.

Enforcement would mean the volume manager standing in the data path for every
volume, which costs a hop on every filesystem read to prevent a mistake only
`fsck` and `mkfs` can make. The claim is checked where the damage would be done,
not where the I/O is.

## 6. Discovery

The volume manager SUBSCRIBES to the `block` class; it does not enumerate it.

The distinction is not stylistic, and the partition manager is the worked
example (`architecture/36-partition-manager-and-block-identity.md` §2,
"Discovery"): a component that enumerated the class once at bring-up would never
probe a disk whose driver registers afterwards, and virtio-blk registers well
after both managers report ready. The volume manager has the same shape:

- Subscribe FIRST, enumerate second, so nothing falls between the two, and drop
  an arrival naming something already known.
- Drop an arrival on the subscriber's OWN endpoint. The registry notifies every
  subscriber including the registrant, so a component that publishes into a
  class it subscribes to sees its own output come back.
- Queue the arrival in the message handler and do the work elsewhere, if the
  work blocks. A handler that blocks stalls the loop it was dispatched from.

What arrives on that subscription is whole disks AND partitions, in one stream,
because the partition manager publishes each partition INTO the `block` class.
A subscriber must expect both. It does not, however, risk consuming its own
output: volumes are published to a different class.

A volume is a record of what a device holds, so it outlives the driver serving
the device: a REMOVE only forgets the buffer grants that ended with the driver.
`VOLUME_IPC_RESCAN_REQ` (arg0 = the DEVICE's `block` instance) re-probes a device
and updates its volume in place, keeping its class instance and its claim;
`mkfs.wfs` and the partition manager send it. No path retires a volume, so a
device that gains a partition table keeps advertising the volume it had.

### The whole-disk volume that should not exist

A disk carrying a partition table must not also be published as a volume. If it
were, `/boot` would appear twice — once as the partition holding it, once as the
disk beneath — and a rule matching on `fstype` would match whichever arrived
first. This is the same failure the `SUBSYSTEM` split fixed one layer down
(`architecture/36-partition-manager-and-block-identity.md` §3), reappearing
because the volume layer flattens exactly the distinction that split
introduced.

Recognition alone does not settle it. A recogniser reading LBA 0 of a partitioned
disk finds a table, matches nothing, and yields `FS_TYPE_UNKNOWN` — which is a
publishable volume, not a suppression, since `ATTR{fstype}=="unknown"` is a
legitimate matcher a rule may use to select a volume no shipped filesystem
claims. "No superblock matched" and "this is not a volume" are different answers
and must not collapse into one.

The suppressing signal is a partition table, which is why `libblkid` carries
`partitions/` beside `superblocks/` rather than only the latter.

**Implemented: the volume manager detects the table in the same read.**
`partition_table.detectScheme` runs over the prefix already fetched for the
recognisers — an MBR is at LBA 0 and a GPT header at LBA 1, both inside it — so
suppression costs no extra I/O, no protocol and no ordering assumption. It reuses
`partition_table.zig` rather than re-reading the signatures, so the objection
that this makes two components readers of the same structure applies to the I/O
and not to the parsing: there is still exactly one parser, and a second
implementation could disagree with the one the partition manager acts on.

An earlier revision of this section preferred a second option — the block
descriptor carrying `scheme` — and that option does not work. A consumer of the
`block` class obtains descriptors by sending `BLOCK_IPC_IDENTIFY_REQ` to the
provider, which for a whole disk is `ata.c` or `virtio_blk.zig`; those read no
tables and report `PARTITION_SCHEME_NONE` forever. The device manager's registry
does upsert by `canonical_id`, so the partition manager could amend the record
there — but that registry has no query opcode (`DEVMGR_QUERY_BLOCK_MOUNT_REQ` was
retired), so the amendment never reaches a class client. Recorded because the
reasoning looks sound until the retrieval path is followed.

The rule either way: **a volume is published for a device that holds a
filesystem, and a device holding a partition table holds partitions instead.**

Note what does NOT suppress. A recogniser finding nothing yields
`FS_TYPE_UNKNOWN`, and that publishes: an unrecognised format reads exactly like
a blank disk, both are legitimate to select with `ATTR{fstype}=="unknown"`, and a
`mkfs` needs to see a device it can format. Only a table suppresses.

## 7. Recognition in practice

A recogniser needs to READ, which makes the volume manager a block client with
the same obligations as any other.

- One transfer buffer for the prefix, acquired by the volume manager and lent to
  each backend, because the CLIENT of a request owns the buffer and the server is
  a transient grantee (`architecture/12-dma-transfers.md`).
- Grants are per PROCESS, not per endpoint or per device. An ATA controller
  serving two drives answers both on one endpoint, so one grant covers them and a
  second attempt is refused as `ALREADY_BORROWED`. Deduplicate by endpoint before
  lending, as `grantBackend` does, keep the set while the backend lives, because a
  disk arriving later may be served by a backend already lent to, and forget a
  backend that ends, because its successor is a new endpoint.
- A partition device is addressed from ITS OWN LBA 0. The partition manager
  rebases every forwarded transfer onto the window, so a descriptor's `lba_start`
  says where the volume SITS and is never an address a client sends. A recogniser
  reading `lba_start` reads past the superblock it was looking for.

The bounded prefix is one figure stated once (`PREFIX_BYTES`, 4096), not per recogniser: it sizes
the buffer, and a recogniser that wants more than the volume manager read cannot
have it without changing that figure deliberately.

### Where the library lives

The recognisers sit beside the service in `src/services/volume_manager/` and have
the shape of `src/drivers/block/partition/partition_table.zig`: a pure module with no `std`, no host calls and no globals, taking
bytes and returning a verdict, with `test` blocks run under `zig test` in the
unit-test target (`tests/unit/test_fs_recognise.zig`). Purity is what makes
exhaustive host testing possible.

One file per format, mirroring `libblkid`'s `superblocks/`. Precedence is a
single ordered table in `recognise.zig`, not a property each recogniser
asserts about itself, so the order is readable in one place.

## 8. The `volume` class and its descriptor

What crosses IPC is a packed struct in a client-owned transfer buffer, on the
conventions of `wasmos_block_descriptor_t`: `version` first and validated by
every reader, layout pinned by `_Static_assert` in C
(`src/drivers/include/wasmos_driver_abi.h`) and comptime asserts in the Zig
mirror.

```c
typedef struct __attribute__((packed)) {
    uint32_t version;          /* VOLUME_DESCRIPTOR_VERSION (1)               */
    uint32_t fs_type;          /* FS_TYPE_*, from a recogniser                */
    uint32_t backing_instance; /* the `block` class instance underneath       */
    uint32_t flags;            /* VOLUME_DESCRIPTOR_FLAG_*                    */
    uint64_t lba_start;        /* offset within the backing device; always 0  */
    uint64_t lba_count;        /* sectors                                     */
    uint32_t sector_bytes;
    uint32_t uuid_len;         /* bytes of `uuid` the format defines          */
    uint8_t  uuid[16];         /* VOLUME_DESCRIPTOR_UUID_MAX, zero-padded     */
    char     label[64];        /* VOLUME_DESCRIPTOR_LABEL_MAX                 */
    char     canonical_id[64]; /* VOLUME_DESCRIPTOR_ID_MAX; volume:block:ata:0p1 */
} wasmos_volume_descriptor_t;  /* 184 bytes */
```

| Flag (`VOLUME_DESCRIPTOR_FLAG_*`) | Value | Meaning                                              |
|-----------------------------------|-------|------------------------------------------------------|
| `PRESENT`                         | 0x01  | the volume exists and can be mounted                 |
| `HAS_LABEL`                       | 0x02  | the format carries a label, possibly empty           |
| `HAS_UUID`                        | 0x04  | the format carries a volume id                       |
| `BOOT`                            | 0x08  | this system booted from it; set by the device manager |
| `CLAIMED`                         | 0x10  | a filesystem service mounted it (§5)                 |
| `READ_ONLY`                       | 0x20  | the backing device refuses writes                    |
| `SYSTEM`                          | 0x40  | its uuid is the one `system.volume=` names; set by the device manager |

`BOOT` and `SYSTEM` are set in the device manager's inventory record only, so
`VOLUME_IPC_IDENTIFY_REQ` does not report them. `SYSTEM` selects the system
volume `/wasmos` (`ATTR{system}`; [System Volumes](42-system-volumes-and-search-paths.md)):
the device manager compares each volume's full uuid field with the
`system.volume` kernel option (`load_system_volume`, `mark_volume_if_system`,
`src/services/device_manager/device_manager.c`).

| Opcode                    | Value | Arguments                                                          |
|---------------------------|-------|--------------------------------------------------------------------|
| `VOLUME_IPC_IDENTIFY_REQ` | 0xE00 | arg0 = volume instance, arg1 = the caller's buffer                 |
| `VOLUME_IPC_CLAIM_REQ`    | 0xE01 | arg0 = volume instance, arg1 = 1 claim / 0 release                 |
| `VOLUME_IPC_RESCAN_REQ`   | 0xE02 | arg0 = `block` instance of the device                              |
| `VOLUME_IPC_IDENTIFY_RESP`| 0xE80 | arg1 = bytes written into the buffer                               |
| `VOLUME_IPC_RESP`         | 0xE81 | arg0 = 0; for a rescan, arg1 = 1 when a volume is present          |
| `VOLUME_IPC_ERROR`        | 0xEFF | arg0 = packed error code                                           |

`DEVMGR_PUBLISH_VOLUME` (0x907) announces the same struct to the device manager as
arg0 = buffer id, arg1 = byte offset, arg2 = size. The service holds up to 16
volumes.

The class instance is **derived, not allocated**: an FNV-1a fingerprint of
a canonical volume id, exactly as the `block` instance is a fingerprint of
`block:ata:0p1`. A counter would renumber volumes between boots.

A publish needs a BORROW and one slot per volume at its own offset. Without the
borrow the device manager's read is refused while class registration still
succeeds, so the volume is listed and every rule addresses an empty registry.

## 9. What this displaces

`wasmos_block_descriptor_t.fs_type` is set to `FS_TYPE_UNKNOWN` by all three
publishers. `ATTR{fstype}` on a block or partition rule compares against it, so
it matches nothing but `unknown`; on a volume rule it matches the volume's
`fs_type`.

The field is in the wrong struct: `fs_type` on a BLOCK device says a disk driver
probed a superblock, which none does and none should. Deferred: retiring the
block descriptor's copy, since a field nothing sets is one a later reader will
trust.

## 10. Constraints inherited from the block layer

**`/boot` mounts from a volume, and no mount rule names a disk.** Both managers
are initfs payloads, so a volume for the ESP exists before `/boot` is mounted, and
`ATTR{boot}=="1"` selects the volume the FIRMWARE loaded this system from. Nothing
on an ESP can supply that identity — its filesystem is ordinary FAT, its label is
firmware-specific (`QEMU VVFAT` here), and an MBR gives it no partition label and
no PARTUUID — so it comes from the bootloader, which reads the MEDIA/HARDDRIVE
node of its own device path into `boot_info`; the kernel publishes the LBA range
as the `boot.partition` kernel-environment variable, and the device manager marks
the volume whose backing partition covers it. The flag is the device manager's
alone: a BOOT bit a publisher sets in its descriptor is discarded on arrival
(`registry_add_volume`, `src/services/device_manager/device_manager.c`), as is a
SYSTEM bit, so no block driver can claim the boot or the system volume.

`fs_fat` parses no partition table. `partition_table.zig` is the only parser in
the system, used by the partition manager to publish partitions and by this
service to detect that a table is there (§6).

Recorded because both constrain the block layer: getting here took two fixes one
layer down, both found because `/boot` mounts
LATER from a volume than it did from a disk rule, and both pre-existing:

- The partition proxy forwarded a client's `dst_borrow_id` to the disk backend. A
  borrow is held per CONTEXT, so that id named a grant between the client and the
  proxy and resolved to nothing for the disk. It REBORROWS now. Invisible until a
  filesystem served FILE reads from a partition. Every transfer names a
  transfer buffer the client lent, and the proxy reborrows the grant the kernel
  says the client made ([Partition Manager](36-partition-manager-and-block-identity.md)).
- Two unbounded waits turned "later" into "never": the kernel's broker self-test
  polled for `font-service` on `PROCESS_RUN_YIELDED`, and `pm_recv_fs_reply`
  blocked with no deadline, so a filesystem that died mid-mount parked the process
  manager for the rest of the boot. Both now block on something that wakes them,
  with a deadline where no wake is guaranteed.

**Two volumes on one disk do not collide on `fs.backend`.** A filesystem driver
derives its class instance from its mount path, which is unique, rather than from
the unit, which every partition of a disk shares (doc 18, "Who Mounts What").

## 11. Boundaries

The volume manager does NOT mount. It publishes volumes; the device manager's
rules choose what mounts on them, `fs_manager` places the mount, and the
filesystem drivers do the mounting.
Keeping the decision in the rule engine is what leaves mount policy in one place
rather than splitting it between a rule file and a service.

Spanning several partitions into one volume — the striped and mirrored sets a
Windows dynamic disk carries — is out of scope. The abstraction admits it later; nothing in the tree needs it now, and
a volume that maps one window of one device is what makes the raw-disk and
partition cases uniform.
