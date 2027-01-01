## sysfs: The System Introspection Filesystem

> **Documentation status: Mixed reference and proposal.** The backend, the
> registration and render protocol, entitlement, sweeping, the built-in
> `version`, `/dev` and the built-in device nodes `null`, `zero` and `urandom`,
> the libsys owner helper, device-manager's `devices/`, fs-manager's `mounts/`,
> the supervisor's `units/` and the process manager's `services/`, `class/`
> and `proc/` (Implementation Order, steps 1-5) are implemented, as are owner
> streams, the opener fs-manager names and vt's `tty` (step 6, but for
> writable leaves), and vt's slot table under `tty/`. Of hotplug (step 7),
> block devices and volumes follow their records; removal of PCI and ACPI
> devices and writable leaves are proposed.
> The work is tracked by #639.

**Related**: [Process and IPC](09-process-and-ipc.md) (endpoints, peer hangup,
class discovery), [Capability and Policy](10-capability-and-policy.md),
[DMA and Transfers](12-dma-transfers.md) (transfer-buffer ownership and
reborrows), [Drivers and Services](15-drivers-and-services.md) (the
supervisor), [Device Manager](16-device-manager-and-bus-enumeration.md),
[Filesystem Stack](18-filesystem-stack.md) (deferred replies, backend identity,
symbolic links), [Virtual Terminal](19-virtual-terminal.md),
[Coroutines and Futures](32-coroutines-futures-promises.md),
[ABI IDL and Error Model](34-abi-idl-and-error-model.md).

---

### Goal

One pseudo-filesystem, mounted at `/sys`, presents the system's live state as
directories and small text files: devices, supervised units, mounts, services,
service classes, processes and terminal slots. `ls`, `cat`, scripts, the explorer and tests
inspect the system through ordinary paths, without a dedicated utility and a
dedicated query opcode per question. The same tree carries the handful of
POSIX device nodes ported software expects (`null`, `zero`, `urandom`, `tty`),
which `/dev` reaches through a symbolic link.

### Scope and Non-Goals

- **In scope:** the subtrees `devices/`, `units/`, `mounts/`, `services/`,
  `class/`, `proc/`, `gfx/` and `tty/`, registered by the services that own
  the data; symbolic
  links between them; the four device nodes; read access to all of it, and
  the writes `null` and `tty` take.
- **Designed, not served in the first version:** writes to registered nodes
  (see Writes). The protocol reserves what they need, so adding them is not a
  protocol break.
- **Not a devfs.** A device here is a service endpoint found by name or class
  and spoken to with typed opcodes and request descriptors in a client-owned
  transfer buffer. sysfs never relays a device's data path: a node DESCRIBES a
  device; it is not a handle to it. The four device nodes are the exception,
  and none of them stands for hardware.

---

### Ownership: sysfs Holds Names, Owners Hold Values

sysfs (`fs_sysfs`, `FS_TYPE_SYSFS`, `kind = FSMGR_BACKEND_PSEUDO`) is a
filesystem backend like tmpfs: fs-manager routes `/sys` to it, and it answers
the FS protocol. Its tree holds NAMES -- directories, leaf files and links --
each registered by an **owner**, the service whose data the node shows, with the
owner's endpoint and a token the owner chose.

sysfs holds no values. A leaf's text is produced by its owner when a reader
opens it. A cached value would be an announced state that drifts from the
owner's own table; asking the owner is the only read that cannot be stale.

| Subtree | Owner | Source of truth |
|---------|-------|-----------------|
| `devices/` | device-manager | its device records (PCI, ACPI, block, volume) |
| `devices/char/null`, `zero`, `urandom` | sysfs itself | none (built in) |
| `devices/char/tty` | vt | its slot table |
| `tty/` | vt | its slot table, its visible and serial-bound slots, the keyboard layout |
| `units/` | supervisor | its unit table |
| `mounts/` | fs-manager | its mount table |
| `services/`, `class/`, `proc/` | process manager | its name table, its class registry, its process table |
| `gfx/` | gfx compositor | its pointer state |
| `version` | sysfs itself | built in |

An owner implements the sysfs owner protocol (Registration, Rendering) on an
endpoint of its own, not the FS protocol. libsys's owner helper
(`wasmos/libsys.h`, "sysfs owners") finds sysfs through its class, builds the
registration descriptors -- one subtree per request, so a refusal costs only
that subtree -- sends one request at a time in the order the owner made them,
registers everything again when a sysfs appears, and answers each
render by calling the owner's render function with the node's token.
device-manager, fs-manager and the supervisor use it. Native services have
its counterpart in native libsys (`wasmos/libsys_native.h`, "sysfs owners";
`wasmos_sys_native_sysfs_owner_*`): the same queueing, batching, replay and
lifetimes over a native event loop, with each render buffer reached through a
borrowed mapping that is unmapped before the answer. It serves LEAF renders
only, no streams, and the native event loop it is bound to serves nothing but
the owner, on an endpoint of its own beside the service's main one. Both are
built from one source ([libsys](14-libsys-and-service-runtime.md), "Shared
Sources"), and both act only on a buffer the requesting sysfs itself lent:
any other buffer a request names is refused unread. The
process manager runs in the kernel and lists its subtrees, which the helper
does not serve, so it speaks the protocol itself (`process_manager_sysfs.c`),
as does the test-only owner, `examples/c/sysfs_probe`.

### Layout

```
/sys/
  version                      sysfs: the protocol version, one line
  devices/                     device-manager
    pci/<SSSS:BB:DD.F>/          vendor device class subclass prog_if irq bars
    acpi/<HID.n>/                hid class irq windows
    block/<id>/                  size block_size partition fstype label
    volume/<id>/                 size fstype label uuid
    char/                        the device nodes
      null zero urandom          sysfs, built in
      tty                        vt
  units/<unit>/                supervisor: state restart pid exit
  mounts/<n>/                  fs-manager: path type source backend_pid
  services/                    process manager, listed by the owner:
    <name>/                      pid endpoint classes
  class/                       process manager, listed by the owner:
    <class>/<instance>           link to ../../services/<name>
  proc/                        process manager, listed by the owner:
    <pid>/                       name state runtime memory ipc ring host
                                 dispatches
  gfx/                         gfx compositor:
    pointer                      the pointer's screen position, "x y"
  tty/                         vt:
    visible                      the visible slot's number
    serial                       the serial-bound slot's number
    keymap                       the active keyboard layout's name
    <n>/                         kind cols rows mode shell (the GUI slot:
                                 no cols rows), and for a pseudo slot owner
```

`/dev` is a symbolic link to `/sys/devices/char`, created in the root tmpfs by
`sysinit.rc`, so `open("/dev/null")` resolves through fs-manager like any link
([Filesystem Stack](18-filesystem-stack.md), "Symbolic Links"). Until the boot
rule has mounted sysfs it dangles, and an open through it is NOT_FOUND.

The directories `devices` and `devices/char` are sysfs's own, built in with the
device nodes in them. device-manager attaches its records below `devices` and
vt attaches `tty` in `devices/char`; neither can claim or remove the
directories, and a sweep of either owner leaves them in place.

**Stable names.** A node is named by an identity that survives a restart of its
owner: a PCI function by `SSSS:BB:DD.F`, an ACPI device by `_HID` plus its
ordinal among the devices of that `_HID` in acpi-bus's namespace order (acpi-bus
reports no `_UID`), a block device or a volume by its canonical id
([Partition Manager](36-partition-manager-and-block-identity.md)), a service by
its name, a class by `class/instance`, a process by its
pid, a unit by its unit name, a mount by its number. Never by a slot index or a
table position.

- **Unit names.** A unit name may hold a path (`fs_sysfs@/sys`), and a node's
  name is one path component, so the directory writes `/` as `%2F` and `%` as
  `%25`: `units/fs_sysfs@%2Fsys`. The escape is reversible, so two units never
  share a directory.
- **Service names.** A service name may hold a path (`tmpfs/home/user`), so
  `services/` escapes it as `units/` does: `services/tmpfs%2Fhome%2Fuser`.
- **Mount numbers.** A mount is named by the number fs-manager gives it when it
  is made, counting from 0, never given again while fs-manager runs. A mount
  path is not a component, and the order mounts are made in varies from boot to
  boot, so a reader finds a mount by its `path` file, not by its number.
  fs-manager is a critical unit and never restarts, so a number lasts as long
  as the mount.

**Values.** One value per file, as text, newline-terminated:
`cat /sys/devices/pci/0000:00:03.0/vendor` prints `0x1af4`. A value that is a
list is one item per line.

**The process manager's subtrees.** All three are `LISTED_DIR`s, named from
the PM's tables when they are read; the PM registers only the three
directories, with each sysfs that appears.

- `services/` lists the entries of the name table whose owner is alive. The
  table keeps a name after its owner dies, until another context claims it,
  so a listing of every entry would show services that no longer answer. A
  service's `pid` is its owner's, `endpoint` the endpoint it registered, and
  `classes` the `<class>/<instance>` it provides at that endpoint, one a line.
- `class/` lists every class with a provider, and `class/<class>/` its
  instances in ascending order, each a link to the service registered at the
  provider's endpoint. A provider no live service names is not listed.
- `proc/` lists every process `ps` shows, zombies included, by pid. A
  process's `name` is its process name, `state` one of `running`, `ready`,
  `blocked`, `zombie` or, before it is first set up to run, `starting`,
  `runtime` the subsystem it belongs to as `ps` prints it
  (`process_t.runtime_tag`: `WARP`, `KERNEL`, `NATIVE`, a broker's `WSCRIPT`,
  ...), `host` the execution environment that runs its code
  (`process_t.host_tag`: the subsystem tag of the package the process manager
  started, so `WARP` for a `#!wamos-script` script the `WSCRIPT` broker
  realises through a WARP executor, and equal to `runtime` for every process no
  broker realised; [Runtime and Packaging](13-runtime-and-packaging.md)),
  `memory` the bytes `ps` reports as its committed
  memory, `ipc` the ids of the endpoints it owns, one a line, and `ring` `3`
  once any thread of the process has been set up to run in user mode (CPL 3 /
  EL0) and `0` otherwise: `process_t.user_mode`, which every entry into user
  mode sets ([Ring 3](11-ring3-isolation-and-separation.md), "User Entry
  Setup"). A WARP process reads `3` from its first guest call on; a native
  service the ring-0 loader runs reads `0`. `ps` prints
  the same value (`process_stats_t.ring`) in its `ring` column. `dispatches`
  is how often the scheduler has put a thread of the process on a CPU, summed
  over the threads it owns now (`process_stats_t.dispatches`, each thread's
  `dispatch_count`). It moves every time the process runs, however briefly,
  so the difference of two reads counts its wakeups in between: an idle
  event-driven service shows the rate of its timers.

**vt's `tty/`.** vt's slot table ([Virtual Terminal](19-virtual-terminal.md),
"Slot kinds"), rendered from the table at every read (`vt_sysfs.c`, host-tested
in `tests/unit/test_vt_sysfs.c`). `visible` and `serial` are the numbers of the
visible and the serial-bound slot; `keymap` is the name of the keyboard layout
the vt decodes with, `builtin` while its built-in US layout does (doc 19,
"Keyboard Layouts"). Each live slot, text and pseudo alike, is a
directory named by its number, which is never given to another slot, as a pid
names a process: `kind` is `gui`, `text` or `pseudo`; `cols` and `rows` its
text geometry, for a pseudo slot the size its master set, and absent on the GUI
slot, which has no text grid; `mode` its line
discipline, `cooked` or `raw`, then `echo on` or `echo off`, as
`cooked, echo on`; `shell` the pid of the process owning the slot's reader
endpoint, `0` when it has none or that endpoint is gone (vt-0's reader is the
compositor); and a pseudo slot's `owner` the pid of the master that opened it,
taken from the source endpoint of its `VT_PTY_OPEN_REQ`. The nodes describe;
none is a stream. A per-slot terminal (`/dev/tty1`, `/dev/pts/N`) is not
served: sysfs relays no data path, and it has no permission model that would
keep one session from reading another's keys. `devices/char/tty`, bound to the
opener's controlling slot, is the only terminal stream. The fixed slots are
registered with `tty/` whenever a sysfs appears; a pseudo slot's directory is
registered when it opens and unregistered when it closes, by
`VT_PTY_CLOSE_REQ` or its master's end. Each slot's directory attaches by its
path, `tty/<n>`, so it is a REGISTER of its own.

---

### Node Kinds

The values are `SYSFS_NODE_DIR` 1, `SYSFS_NODE_LEAF` 2, `SYSFS_NODE_LINK` 3,
`SYSFS_NODE_LISTED_DIR` 4 and `SYSFS_NODE_STREAM` 5.

| Kind | Children | Read | Registered with |
|------|----------|------|-----------------|
| `DIR` | registered | READDIR from the tree | name |
| `LEAF` | none | a snapshot the owner renders at OPEN | name |
| `LINK` | none | a redirect to its target | name, target |
| `LISTED_DIR` | named by the owner on demand | READDIR and lookup forwarded to the owner | name |
| `STREAM` | none | every READ and WRITE served as it comes | name |

- **`LEAF`.** OPEN asks the owner to render the value (Rendering). The text it
  writes is that descriptor's snapshot: READ and SEEK serve from it, CLOSE frees
  it. A reader sees one consistent value even when it changes while being read.
  STAT before OPEN reports size 0; readers read to end of file
  (`src/utils/cat` never sizes a read by STAT).
- **`LINK`.** The target is registered with the node and held by sysfs, the
  one value it does hold: it is structure, not state. A walk that meets a link
  answers `FS_IPC_SYMLINK_REDIRECT` exactly as tmpfs and WFS do, and
  fs-manager follows it, so `class/` leads into `services/` and `/dev` into
  `devices/char`. A STAT under `FS_PATH_NOFOLLOW` reports `S_IFLNK | 0777`.
- **`LISTED_DIR`.** For a set that changes faster than registering each member
  is worth -- `proc/`, one entry per live process. Its children are not in the
  tree. READDIR is paged through the owner (`SYSFS_LIST_REQ`), and a path below
  it is resolved one component at a time by the owner (`SYSFS_LOOKUP_REQ`),
  which answers a token and a kind for the child; from there on the child is
  read like a registered node.
- **`STREAM`.** No snapshot and no size: STAT reports size 0 and the
  character-device type (`S_IFCHR`; mode `0666` for `null` and an owner's
  stream such as `tty`, `0444` for `zero` and `urandom`), SEEK succeeds and moves nothing, and each READ or WRITE is served as
  it arrives. `null`, `zero` and `urandom` are streams sysfs serves itself:
  `null` reads as end of file and accepts and discards every write, `zero`
  fills every read, and `urandom` fills every read from the `hrng` class
  provider (`virtio-rng`, [Drivers and Services](15-drivers-and-services.md)).
  Each READ of `urandom` is one `HRNG_IPC_GET_BYTES_REQ` of at most 4096 bytes
  into a buffer sysfs owns and lends WRITE, answered when the provider replies
  and bounded by the owner deadline. With no provider the READ fails with
  `WASMOS_ERR_HRNG_NOT_READY`; a stream never reads as end of file. sysfs
  finds the provider by subscribing to the class and then enumerating it, and
  follows its ADD and REMOVE events. WASI `random_get` is not used: it reads
  the CPU's random-number instruction and fails on a CPU without one, while
  the `hrng` provider serves every machine with a virtio-rng. `tty` is a
  stream its owner serves (Writes).

---

### Registration

Two requests reach sysfs on its service endpoint (the `sysfs` service class),
not through fs-manager:

- **`SYSFS_REGISTER_REQ`** adds nodes. Its payload is a descriptor in a transfer
  buffer the OWNER owns and lends READ (`arg0 = buffer_id`, `arg1 = offset`,
  `arg2 = size`): registration is the owner's request, so the owner is the
  client of the exchange ([DMA and Transfers](12-dma-transfers.md)). Paths and
  names grow, so none of it travels in argument words.
- **`SYSFS_UNREGISTER_REQ`** removes the node a token names and everything below
  it: removing a device is one message.
- Both are answered with `SYSFS_IPC_RESP` or `SYSFS_IPC_ERROR` and a packed
  code in `arg0`. A REGISTER's RESP carries the number of entries applied in
  `arg1`, its ERROR the index of the entry refused. The owner handles the
  answer in its own loop and never waits for it.

The descriptor is a `wasmos_sysfs_register_header_t` -- version, entry count --
followed by `wasmos_sysfs_entry_t` entries, packed in order with no padding
between them; names and targets carry no terminator:

```
uint64_t parent_token;   /* 0: `name` is a path from /sys at which to attach  */
uint64_t token;          /* the owner's name for this node; unique per owner   */
uint8_t  kind;           /* DIR, LEAF, LINK, LISTED_DIR, STREAM                */
uint8_t  flags;          /* reserved for WRITABLE (Writes); 0 until served     */
uint16_t name_len;       /* bytes of name that follow                          */
uint16_t target_len;     /* LINK: bytes of target after the name; else 0      */
uint16_t reserved;       /* 0                                                  */
char     name[name_len], target[target_len];
```

Entries are applied in order, so a directory and its eight attributes are one
request. A parent must be registered earlier in the same request or before it.
Tokens are the owner's choice, so the reply carries no ids: an owner encodes
whatever it needs to find its record again, typically an identity and a
generation, and a token whose generation is over is how an owner recognises a
render for a node that has since gone.

A request is applied whole or not at all, and is refused for a name already
taken at that place, an unknown parent, a path outside the owner's entitlement,
a token already naming another of the owner's nodes, a malformed entry, or a
full tree. An entry identical to a node the same owner holds -- same place,
token, kind and target -- is accepted and changes nothing.

### Entitlement

Registering requires the `sysfs.register` capability (a new kernel capability
kind, checked with `wasmos_ipc_endpoint_has_cap` on the request's source). It
says that a service may register at all; WHERE it may register is sysfs's own
table, mapping a path to the service name its owner registers under:

| Path | Owner | Identified by |
|------|-------|---------------|
| `devices` | device-manager | service name `devmgr.inv` |
| `devices/char/tty` | vt | service name `vt` |
| `units` | supervisor | service name `supervisor` |
| `mounts` | fs-manager | service name `fs.vfs` |
| `services`, `class`, `proc` | process manager | the process-manager endpoint every process is given in its spawn-info |
| `gfx` | gfx compositor | service name `gfx` |
| `tty` | vt | service name `vt` |
| `test` | the test-only owner | service name `sysfs.test` |

The longest entry prefixing a path decides, as mount routing does: `vt` may
register `devices/char/tty` and nothing else under `devices/`. A REGISTER
whose source context is not the context that holds the entry's service name in
the process manager's registry (or, for the process manager's subtrees, the
context of its endpoint) is refused as not entitled. sysfs resolves that
name with a deferred lookup and keeps the result until the owner's context
ends. It takes the answer only from the process manager's endpoint, which no
guest can send as, and refuses on it only when the lookup was sent after the
registration arrived: an older answer may predate the owner's own name
registration. A lookup unanswered within the owner deadline refuses the
registrations waiting on it with `WASMOS_TIMEOUT`. The process manager runs in
the kernel as a process with a context of its own, which owns its endpoints;
the PM grants that context `sysfs.register` when it starts. The built-in
nodes belong to sysfs, are in place before the first registration is
accepted, and cannot be claimed.

---

### Rendering

A read of a `LEAF` is an exchange in which sysfs is the client:

1. fs-manager sends OPEN. sysfs walks its tree to the leaf, acquires a render
   buffer it OWNS, writes a `wasmos_sysfs_request_t` (token, cursor, the
   offset and capacity of the answer region, and for a LOOKUP the length of
   the name that follows it) at its start, lends it READ and WRITE to the
   owner, and sends `SYSFS_RENDER_REQ` naming the buffer. The OPEN is now a
   pending record; sysfs returns to its loop.
2. The owner reads the request, writes the value into the answer region and
   answers with its length in `arg1`, or with the packed code for a token it
   no longer knows (node gone).
3. sysfs keeps the buffer as the descriptor's snapshot and answers the OPEN.
   READ copies from it into the reader's buffer; CLOSE releases it, which
   revokes the owner's grant with it.

`SYSFS_LIST_REQ` (token, cursor) and `SYSFS_LOOKUP_REQ` (token, name) follow the
same shape for a `LISTED_DIR`: sysfs owns the page buffer, the owner fills one
page of names and kinds -- entries in the registration format -- and answers
with the bytes and entries written and the cursor to continue from (0 when
the listing is complete), and READDIR of
`proc/` with many processes pages through the owner rather than rendering
everything at once.

sysfs names each failed render, list or lookup in the kernel log with the
owner's context, except a lookup the owner answered NOT_FOUND: that is a path
that does not exist, which a reader meets at every mistyped name.

A render has a deadline of 5 s. An owner that does not answer in time fails the OPEN
with an owner-timeout code; an owner whose endpoint hangs up fails it at once.
Neither is retried.

Snapshots are bounded per opener context (64, `SNAPSHOT_LIMIT`, each in a
4096-byte buffer that also holds the request), that context's renders still in
flight counted with them; the opener is the one fs-manager names (§"Owner
Streams", "The opener"), 0 for every OPEN that names none. An OPEN that would
exceed its context's bound is refused with the final
`WASMOS_ERR_SYSFS_SNAPSHOT_LIMIT`, like `EMFILE`, and another context still
opens; a context's count falls at its CLOSEs, which fs-manager sends for a
client that ended. A request waiting on an owner holds its buffer until the
answer or the deadline. fs-manager holds every descriptor, so its end closes
them all.

### Never Blocking

No party to this protocol waits for an answer: sysfs answers fs-manager from
pending records, renders are futures with a deadline, and an owner sends a
registration and carries on. Two loops make any wait a deadlock:

- **fs-manager → sysfs → fs-manager.** Reading `/sys/mounts/0/path` is a
  request fs-manager routes to sysfs, which asks fs-manager to render it. Both
  ends serve from their loops, so the render is answered while the read is
  pending: fs-manager's owner endpoint is in the select set its main loop parks
  on, and the loop serves the owner endpoint at the top of every turn.
- **fs-manager → sysfs → device-manager → fs-manager.** device-manager reads its
  rules and spawns its drivers through fs-manager. If it waited on a REGISTER
  reply while sysfs waited on one of its renders, neither would move. It does
  neither: the reply is handled in its loop, and the render is answered from an
  endpoint it services during bring-up.

- **The process manager.** Every process sends it requests, and its spawn path
  reads packages through fs-manager. It answers sysfs's lists, lookups and
  renders from its own loop -- its owner endpoint is in the select set the
  loop parks on -- and sends its one registration per sysfs without waiting
  for the answer.

These are the same terms fs-manager already keeps with its backends
([Filesystem Stack](18-filesystem-stack.md), "Deferred Replies"), extended to
sysfs's own peers. fs-manager's requests arrive as plain IPC or on completion
channels ([Completion Ports](33-completion-ports.md), "The backend
protocol"); a channel request that waits on an owner keeps its handle
reference in its pending record and completes from the record's end, as an
IPC request is answered from it. No synchronous call (`wasmos_ipc_call`, send-then-select)
appears on either side.

### Lifetimes

- **An owner ends.** The `WASMOS_IPC_HANGUP` its context's end raises
  makes sysfs remove every node it registered and fail every render pending on
  it. A crashed owner leaves nothing behind, and a restarted one registers
  afresh.
- **A node goes while open.** An unregister removes the name at once. A
  descriptor already open keeps reading its snapshot until CLOSE; a new OPEN
  fails as not found. A render that races the unregister is answered "node
  gone" by the owner, and the OPEN fails with that code.
- **sysfs restarts.** A restarted sysfs starts empty, while device-manager has
  held its records since boot. Every owner subscribes to the `sysfs` service
  class and, on its ADD, registers its whole subtree again from its own table.
  An owner never assumes an earlier registration survived. Replay is
  idempotent: a name the same owner already holds at the same place is
  accepted, so an ADD that arrives while an owner is mid-update does no harm.
  An owner learns of the old sysfs's end from the class REMOVE, or earlier
  from its hangup while a registration is in flight: the libsys owner helper
  then releases what it lent, drops its queue and reports the request
  refused with `WASMOS_PEER_GONE` (`wasmos_sys_sysfs_owner_*`, libsys.h;
  `wasmos_sys_native_sysfs_owner_*`, libsys_native.h).
- **Hotplug.** device-manager registers a device when its record is published
  and unregisters it when its record is retired or removed, a PCI or ACPI
  device included (`DEVMGR_UNPUBLISH_DEVICE_DESC`, a dead publisher's hold
  ending); the record's generation in the token turns a render for the old
  device into "node gone" ([Device Lifecycle](43-device-lifecycle.md),
  "sysfs").

---

### Writes

WRITE, MKDIR, UNLINK, RMDIR, RENAME and SYMLINK of a registered `DIR`,
`LEAF`, `LINK` or `LISTED_DIR` are refused with `WASMOS_ERR_FS_READ_ONLY`, and
the `flags` field of a registration entry must be 0. What takes writes is a
stream: the built-in `null`, which accepts and discards them, and a `STREAM`
an owner registers, whose owner serves every READ and WRITE (Owner Streams). A
writing OPEN of any other node is refused before its owner is asked.

Writable leaves are reserved in the protocol, so that adding them changes no
existing message: a registration entry marked `WRITABLE` will admit WRITE on
that node, forwarded as `SYSFS_WRITE_REQ` (token, bytes) and answered when the
owner has applied or refused the value whole. Control actions remain the
owner's own opcodes; a writable leaf is a setting, not a command channel. None
is served until a first setting needs one.

#### Owner Streams

An owner registers a node of kind `STREAM`; sysfs then forwards each OPEN,
READ, WRITE and CLOSE of it to the owner, which serves the bytes itself.
`tty` is the first: vt serves it, reading and writing the terminal of the
process that opened it.

- **The opener.** fs-manager names the context that opened a file in every
  OPEN it forwards to a backend ([Filesystem Stack](18-filesystem-stack.md),
  "Transfer-Buffer Borrow Semantics"), and sysfs passes it to the owner. Any
  process that finds sysfs's FS endpoint can send it an OPEN, on IPC or on a
  channel, so sysfs believes the record only from the context that holds the
  service name `fs.vfs`, followed through the libsys service watch
  ([Completion Ports](33-completion-ports.md), "What a backend believes, and
  from whom"); from any other context, or before the holder is resolved, the
  opener is 0. An owner that serves a
  process by its context, as `tty` does, refuses an opener of 0. The open
  flags an owner is told are the O_* flags alone, without fs-manager's
  `FS_PATH_NOFOLLOW`.
- **The request.** Every stream request is a `wasmos_sysfs_stream_request_t`
  (`wasmos_driver_abi.h`) at offset 0 of a buffer sysfs owns and lends the
  owner READ (`arg0 = buffer_id`, `arg1 = 0`, `arg2 = size`), as a render's is:
  sysfs is the client of the exchange. It names the node's token, sysfs's id
  for the open descriptor (`stream`, unique among sysfs's open descriptors
  while it is open), and for an OPEN the opener's context and open flags.
- **OPEN** (`SYSFS_STREAM_OPEN_REQ`). The owner accepts with `SYSFS_IPC_RESP`
  or refuses with a packed code, which fails the OPEN. Until it answers, the
  descriptor does not exist. The owner deadline applies.
- **READ** (`SYSFS_STREAM_READ_REQ`) and **WRITE** (`SYSFS_STREAM_WRITE_REQ`).
  On IPC the data never passes through sysfs: sysfs reborrows the grant
  fs-manager forwarded with the request to the owner for the length of that
  one request ([DMA and Transfers](12-dma-transfers.md), as a filesystem
  backend extends the chain to a block server), and names the reader's
  buffer, the reborrow and the byte count in the request. On a channel the
  reader's range is a result target, which is not reborrowed downstream:
  sysfs lends the owner a data buffer of its own instead, at most 4096 bytes
  per request, copies a WRITE's bytes into it before asking, and writes a
  READ's into the target when the owner answers
  ([Completion Ports](33-completion-ports.md), "The backend protocol"). The
  owner sees the same request either way: it writes at most the byte count at
  offset 0 of the named buffer, or reads them from it, and answers with the
  count in `arg1`. sysfs unborrows its reborrow, or releases its data buffer,
  when the request ends, which revokes the owner's access with it. A READ
  answered with 0 bytes reads as end of file.
- **A READ may wait.** A stream READ has no deadline: the owner answers it when
  it has at least one byte, which for `tty` is when a key is typed. It ends
  early only when the descriptor is closed or the owner goes away. One READ per
  descriptor is in flight at a time: a second, which libc never sends (it
  waits for each READ's answer), is refused with a final
  `WASMOS_ERR_FS_BUSY`. A WRITE passes a READ that waits, so a `tty` opened
  read-write is written while its READ waits for a key. A WRITE keeps the
  owner deadline. While a READ waits, the request occupies one of fs-manager's
  request records ([Filesystem Stack](18-filesystem-stack.md), "Deferred
  Replies").
- **CLOSE** (`SYSFS_STREAM_CLOSE_REQ`). sysfs ends the descriptor at once and
  answers fs-manager without waiting; the owner's answer is not awaited. A READ
  still waiting on the descriptor -- its opener has ended and fs-manager is
  closing what it left open -- fails with `WASMOS_ERR_FS_BAD_FD`, its reborrow
  is unborrowed, and the owner drops it: an answer for a stream that is closed
  is discarded.
- **The node goes.** An unregister removes the name, so a new OPEN fails as
  not found; a descriptor already open keeps forwarding to the owner, which
  answers a token it no longer serves with `WASMOS_ERR_SYSFS_NODE_GONE`.
- **An OPEN ends unanswered.** An OPEN that fails at the owner deadline, or
  whose answer would reach a fs-manager that has ended, is closed at the owner
  with `SYSFS_STREAM_CLOSE_REQ`, so an owner that accepts it late does not hold
  a descriptor nobody uses.
- **The owner ends.** Its context's hangup fails every request waiting on
  the owner, and every descriptor open on one of its streams fails its next
  READ or WRITE with `WASMOS_ERR_SYSFS_NODE_GONE` until it is closed.

#### `tty`

vt registers `devices/char/tty`, so `/dev/tty` reaches it through the `/dev`
link. An OPEN is accepted when the opener has a controlling slot
(`process_t.ctty`, [Virtual Terminal](19-virtual-terminal.md)), which vt asks
the kernel for (`console_ctty_of`), and refused otherwise; the descriptor is
bound to that slot for its life.

- A WRITE puts the bytes on the slot as the opener's console output would go.
- A READ takes input typed on the slot after the OPEN. Input is duplicated:
  every byte the slot's line discipline commits goes to the slot's own queue,
  which the shell reads, AND to each open `tty` descriptor bound to that slot,
  each with its own queue. No reader takes a byte from another. A READ waits
  while its queue is empty, and returns what the queue holds, up to its
  length: where the slot's line discipline is canonical the queue fills a
  line at a time, where it is raw, as the shell keeps it, a byte at a time, so
  a READ can return part of a line. An answer vt could not send -- sysfs's
  queue was full -- leaves its bytes queued and the READ waiting.
- When the slot closes -- a pseudo slot whose master ended -- a READ reads end
  of file and a WRITE is refused with `WASMOS_ERR_VT_TTY_HUNG_UP`.
- vt serves the node through the libsys owner helper
  (`wasmos_sys_sysfs_owner_serve_streams`) on an endpoint of its own; when a
  sysfs appears, the descriptors another sysfs opened are forgotten with it.

---

### Placement and Identity

sysfs is placed by a device-manager rule, as the tmpfs instances are:

```
SUBSYSTEM=="boot", ENV{MOUNT}="/sys", ENV{FSTYPE}="sysfs"
```

fs-manager submits it to the supervisor as `fs_sysfs@/sys` with
`restart=on-failure`. It answers `FSMGR_IPC_BACKEND_INFO_REQ` with
`kind = FSMGR_BACKEND_PSEUDO` and `fs_type = FS_TYPE_SYSFS`, and `mount` lists
it as `fs-sysfs`. The boot script creates `/dev -> /sys/devices/char`, which
dangles until the rule has run.

### ABI

- `FS_TYPE_SYSFS` in `abi/constants.yaml`, with its row in
  `fsmgr_backend_fs_name` and in fs-manager's filesystem-type table.
- A `sysfs` subsystem in `abi/opcodes.yaml`: `SYSFS_REGISTER_REQ`,
  `SYSFS_UNREGISTER_REQ`, `SYSFS_RENDER_REQ`, `SYSFS_LIST_REQ`,
  `SYSFS_LOOKUP_REQ`, `SYSFS_STREAM_OPEN_REQ`, `SYSFS_STREAM_READ_REQ`,
  `SYSFS_STREAM_WRITE_REQ`, `SYSFS_STREAM_CLOSE_REQ`, `SYSFS_IPC_RESP`,
  `SYSFS_IPC_ERROR`, and `SYSFS_WRITE_REQ` reserved. The registration
  descriptor, the request record, the stream request record and fs-manager's
  OPEN opener record are hand-written in `wasmos_driver_abi.h`, as the block descriptors
  are; the node kinds and entry flags are generated constants.

  | Opcode                    | Value  | Direction      |
  |---------------------------|--------|----------------|
  | `SYSFS_REGISTER_REQ`      | 0x1900 | owner to sysfs |
  | `SYSFS_UNREGISTER_REQ`    | 0x1901 | owner to sysfs |
  | `SYSFS_RENDER_REQ`        | 0x1902 | sysfs to owner |
  | `SYSFS_LIST_REQ`          | 0x1903 | sysfs to owner |
  | `SYSFS_LOOKUP_REQ`        | 0x1904 | sysfs to owner |
  | `SYSFS_WRITE_REQ`         | 0x1905 | reserved       |
  | `SYSFS_STREAM_OPEN_REQ`   | 0x1906 | sysfs to owner |
  | `SYSFS_STREAM_READ_REQ`   | 0x1907 | sysfs to owner |
  | `SYSFS_STREAM_WRITE_REQ`  | 0x1908 | sysfs to owner |
  | `SYSFS_STREAM_CLOSE_REQ`  | 0x1909 | sysfs to owner |
  | `SYSFS_IPC_RESP`          | 0x1980 | answer         |
  | `SYSFS_IPC_ERROR`         | 0x19FF | answer         |

  The two request records, version 1:

  ```c
  typedef struct {
      uint32_t version;    /* the record's version                       */
      uint32_t cursor;     /* LIST: the first child to name              */
      uint64_t token;
      uint32_t out_offset; /* where the answer goes in this buffer       */
      uint32_t out_cap;
      uint16_t name_len;   /* LOOKUP: bytes of name after the record     */
      uint16_t reserved0;
      uint32_t reserved1;
  } wasmos_sysfs_request_t;         /* 32 bytes */

  typedef struct {
      uint32_t version;
      uint32_t stream;         /* sysfs's id for the open descriptor     */
      uint64_t token;
      uint32_t opener_context; /* OPEN; 0 when not attested              */
      uint32_t flags;          /* OPEN: the O_* flags                    */
      int32_t  data_buffer;    /* READ, WRITE: the reader's buffer       */
      int32_t  data_borrow;    /* READ, WRITE: sysfs's reborrow          */
      uint32_t len;
      uint32_t reserved;
  } wasmos_sysfs_stream_request_t;  /* 40 bytes */
  ```
- Packed codes in the `sysfs` domain of `abi/errors.yaml`: node gone, name
  taken, parent unknown, not entitled, owner timeout, bad request.
- The `sysfs.register` capability kind (`CAP_SYSFS_REGISTER`,
  [Capability and Policy](10-capability-and-policy.md)).

### Implementation Order

1. The backend over a registered tree, with the built-in nodes, the
   registration and render protocol, entitlement and sweeping, and a test-only
   owner; the tree and its bookkeeping behind a host-testable seam, as
   `fs_tmpfs_store.zig` is for tmpfs.
2. `/dev` and the built-in device nodes `null`, `zero` and `urandom`.
3. device-manager registers `devices/`, through the libsys owner helper that
   arrives with it.
4. fs-manager registers `mounts/`; the supervisor registers `units/`.
5. The process manager registers `services/` and `class/`, and lists `proc/`.
6. The write path: owner streams with `tty` as the first, and writable
   leaves when a first setting needs one.
7. Hotplug: registration follows record publication and retirement (Lifetimes).
