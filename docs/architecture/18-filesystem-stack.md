## Filesystem Stack

> **Documentation status: Implemented reference.** The VFS router, mounting and
> unmounting, symbolic links, open-file listing, and the initfs, FAT, WFS, tmpfs
> and sysfs backends are implemented. The one open item described here is the
> retirement of `FS_IPC_READ_PATH` (Structural Invariants, 4, #152).

This document describes the filesystem stack: the `fs_manager` VFS router,
the backend registration model, the client state allocator, the FS IPC opcode
table, the `fs_fat`, `fs_wfs`, `fs_init` and `fs_tmpfs` backends, and the
transfer-buffer borrow semantics used for data transfers. The `fs_sysfs` backend
has its own document ([sysfs](40-sysfs.md)).

**Sources**: `src/services/fs_manager/`,
`src/drivers/fs/fat/`,
`src/drivers/fs/init/`,
`src/drivers/fs/tmpfs/`,
`src/drivers/fs/wfs/`,
`src/drivers/include/wasmos_driver_abi.h`,
`abi/opcodes.yaml` (`fs`, `fs_manager`)

---

### Overview

The filesystem stack is a three-layer hierarchy:

```
WASM service (client)
       │  FS IPC (0x400–0x4FF)
       ▼
  fs_manager  ← VFS router; multiplexes by path prefix
       │  completion channels (the same FS_IPC_* opcodes)
       ├──► fs_fat    ← FAT12/16/32, read-write
       ├──► fs_wfs    ← WFS, journalled, read-write
       ├──► fs_init   ← read-only in-memory initramfs
       ├──► fs_tmpfs  ← read-write in-memory filesystem
       └──► fs_sysfs  ← system introspection at /sys, rendered by its owners
```

Both layers use the same FS opcode set. A client reaches `fs_manager` over a
completion channel to `fs.vfs`; only the process manager sends `FS_IPC_*`
requests as plain IPC, and `fs_manager`'s own protocol (`FSMGR_IPC_*`: mount
administration, `QUERY_MOUNTS`, `LIST_OPEN`, `MOUNT_WAIT`, `CLONE_CWD`) stays
plain IPC. `fs_manager` reaches every backend only over completion channels
([Completion Ports](33-completion-ports.md), "The backend link"), one request
per SQ record and one completion per CQ slot. `fs_manager` acts as a
transparent proxy: it receives a request from a client, determines which
backend owns the path, submits the request, and relays the completion. It never
waits for that completion (see Deferred Replies below).

---

### `fs_manager` — VFS Router

**Source**: `src/services/fs_manager/`

#### Backend Registry

```c
#define FS_BACKEND_CAP 16

typedef struct {
    uint8_t  in_use;
    uint8_t  kind;                                /* FSMGR_BACKEND_BLOCK / _PSEUDO */
    int32_t  endpoint;
    uint32_t fs_type;                             /* FS_TYPE_* */
    uint8_t  slot;                                /* per-kind ordinal, diagnostics only */
    char     source_id[BLOCK_DESCRIPTOR_ID_MAX];  /* 64; empty without a device */
    char     mount_path[FSMGR_MOUNT_PATH_MAX];    /* 64, NUL included */
    int32_t  pid;
    uint32_t mount_id;                            /* the mount's name under /sys/mounts */
} fs_backend_t;
```

Up to FS_BACKEND_CAP (16) backends can be registered simultaneously. Each is identified by its
`mount_path`, an absolute canonical path (`"/"`, `"/boot"`, `"/mnt/usb"`)
normalized by `fsmgr_mount_path_from_reported` from whatever the backend
reported. Routing forwards a request to the backend whose `mount_path` is the
longest whole-segment prefix of it.

A mount POINT is an ordinary directory: `fs_manager` creates it in the filesystem
that covers it when the mount registers (`fsmgr_ensure_mount_points`), walking
the ancestors so a mount at `/mnt/usb` gets `/mnt` too. That is what lets
`readdir(/)` be a plain forwarded readdir — the mount names in it are entries the
root filesystem holds, not names `fs_manager` appended to the reply. It runs after
every registration and is idempotent, because a volume can mount before the root
filesystem does and its point has to appear once the root arrives.

#### Who Mounts What

`/init` and `/boot` are bootstrap and cannot be unmounted. `/init` is a boot
module the supervisor starts, as is the tmpfs at `/`, and `/boot` carries the
driver images most other filesystems are loaded from, so it must be standing
before anything can be asked to mount. These are therefore established by the
code that has to run before `fs_manager` can act: the supervisor's bootstrap
units (`fs-manager`, `fs-tmpfs`, `fs-init`, `device-manager`, in that order), and
a device-manager rule with `RUN+=`.

Every other filesystem is `fs_manager`'s mount. A device-manager rule naming
`ENV{FSTYPE}` sends `FSMGR_IPC_MOUNT_REQ` rather than spawning a driver, so the
rule states policy — this volume, that path, that type — and `fs_manager` decides
which module implements the type and spawns it. `ATTR{fstype}` and `ENV{FSTYPE}`
are different fields: the first MATCHES what a recogniser found on the volume,
the second DECLARES what to mount it as, and a rule may match on one and mount as
the other.

The reason is ownership, not tidiness. The service that holds the mount table,
answers `mount` and serves every path through the mount is then also the one
that owns the backend behind it, which is what makes the mount removable: a
driver the device manager spawned is not `fs_manager`'s to stop.

**A backend is a supervised unit.** `fs_manager` does not spawn it; it submits
it to the supervisor (`SUPERVISOR_IPC_SUBMIT_REQ`) as `<driver>@<mount path>`
-- `fs_wfs@/wfs`, `fs_tmpfs@/home/user` -- with `restart=on-failure` and the
mount's startup arguments. The name is derived from the mount, so it is unique
by construction and survives a restart; a unit name is at most
`SUPERVISOR_UNIT_NAME_MAX` (35) characters, so a mount path that would make a
longer one is refused with `WASMOS_ERR_FS_PATH_TOO_LONG`. A backend that dies is
restarted, and its mount returns when the successor registers: the class REMOVE
drops the mount and the class ADD brings it back, exactly as for any backend.
What the dead process held is lost with it -- an open file on the mount is a
`WASMOS_ERR_FS_BAD_FD` afterwards, and a path under the mount resolves in the
covering filesystem until the successor registers. A backend the supervisor
gives up on leaves its unit `failed` and its mount gone; `svc start` brings it
back. `fs_manager` holds `svc.control` for this, and finds the supervisor with
one lookup at startup, answered in its loop.

A block-backed rule additionally names the volume, by the canonical id of the
device that matched — the single device token a filesystem driver receives.
Nothing tells a driver its backend or its unit any more: it resolves the block
server from the id's class instance and reads everything else off the descriptor
it IDENTIFYs, so one place spells a disk and it is the publisher. `fs_fat`
validated a `driver=`/`unit=` pair it then never used, and `fs_wfs` built its
service name and class instance out of `unit=`; both now derive their class
instance from the MOUNT PATH, as `fs_tmpfs` always did. A path is unique by
construction because `fs_manager` refuses a second mount at one, while a unit is
backend-local and a partition reports the unit of the disk beneath it — so two
partitions of one disk, or an ATA unit 2 against a virtio-blk device at slot 0
function 2, derived one instance and the second registration was refused with its
mount never appearing.

The request the device manager sends is the same one `mount(1)` sends, and it is
NOT waited on. `fs_manager` has the supervisor spawn the backend through the process manager, which
reads the module back through `fs_manager`; a device manager blocking on that
reply would hold its own query endpoint shut for the whole bring-up of a driver,
and everything it answers is upstream of one. The reply is matched later, on a
dedicated endpoint, and retires the rule then.

#### Establishing a Mount

`FSMGR_IPC_MOUNT_REQ` places a filesystem. The request carries a `key=value`
DESCRIPTOR in a client-owned transfer buffer — `type=`, `mount=`, `source=`
for a type that has a device, and `ro=1` for a read-only mount (Read-Only
Mounts, below) — rather than packed arguments, because what a filesystem needs
in order to be placed differs per type and the set grows.

`fs_manager` implements no filesystem. It validates the placement and asks the
supervisor to run the driver for `type`, which receives `mount=` (and
`id=<source>`, and `ro=1`) as startup arguments — the same contract a
device-manager rule's `ENV{MOUNT}` uses, so placement is ONE mechanism whether a
mount comes from a boot rule or from a request. The type-to-driver table is
`g_fstypes` in `fs_manager.c`:

| `type=`  | Driver                                | `source=` | `ro=1`  |
|----------|---------------------------------------|-----------|---------|
| `tmpfs`  | `/init/system/drivers/fs_tmpfs.wap`   | refused   | refused |
| `fat`    | `/init/system/drivers/fs_fat.wap`     | required  | taken   |
| `wfs`    | `/init/system/drivers/fs_wfs.wap`     | required  | refused |
| `sysfs`  | `/wasmos/system/drivers/fs_sysfs.wap` | refused   | refused |

`source` is required for a disk-backed type rather than optional. The drivers can
self-select a volume when given none, but a mount that picks its own device is not
the mount the caller asked for, and the caller cannot discover which one it got.

**The reply is deferred, and must be.** The supervisor spawns the backend
through the process manager, which READS the driver module through
`fs_manager`. An `fs_manager` that blocked on any part of the exchange would be
the one service unable to answer that read -- a mutual wait, not a slow path. So
the submission is sent with the SERVICE endpoint as its reply address and
`fs_manager` returns to its loop, where it serves the module read like any other
request. The supervisor answers once it has accepted the unit; the mount is
answered when the backend has registered, with the backend's pid, or refused
with `WASMOS_ERR_FS_NOT_READY` when it has not registered within 15 s, in which
case its unit is retracted. One mount request is in flight at a time; a second
is refused with `WASMOS_ERR_FS_MOUNT_PENDING`, final for that request (nothing
retries it; a later MOUNT may succeed). A mount at a path whose unit is still
held -- its backend restarting, or the previous mount there still being
retracted -- is refused with `WASMOS_ERR_FS_BUSY`, final as well.

This is the general shape for any request `fs_manager` cannot answer from its own
state: defer, do not block. `fs_manager` is below everything that needs a file.

Refusals: `WASMOS_ERR_FS_MOUNT_EXISTS` (a mount already occupies that path;
mounts do not stack), `WASMOS_ERR_FS_MOUNT_FSTYPE` (no driver for that type, a
type/source mismatch, or `ro=1` for a type without a read-only mode),
`WASMOS_ERR_FS_BAD_ARGS` (an `ro=` value other than `0` or `1`),
`WASMOS_ERR_FS_NOT_READY` (the driver did not come up),
`WASMOS_ERR_FS_NOT_DIR` (the path names something other than a directory),
`WASMOS_ERR_FS_PATH_TOO_LONG` (the path or the unit name derived from it does not
fit), `WASMOS_ERR_FS_MOUNT_PENDING` and `WASMOS_ERR_FS_BUSY` (above).

#### Read-Only Mounts

A mount is read-only when whoever places it asks: a device-manager rule with
`ENV{RO}="1"` ([15](15-drivers-and-services.md), "Rule Syntax"), or a mount request with `ro=1` in
its descriptor (`mount -t fat -o ro ...`). The key has one spelling at every
hop -- `ENV{RO}` on the rule, `ro=1` in the descriptor, `ro=1` among the
driver's startup arguments -- and takes `1` or `0`; any other value refuses the
rule line, the request (`WASMOS_ERR_FS_BAD_ARGS`) or the driver's start (it
parks), so a misspelt key never mounts a volume writable. `ENV{RO}="1"` needs
`ENV{FSTYPE}`: the rule puts `ro=1` in the mount descriptor and `fs_manager`,
the one authority on which types have a read-only mode, passes it on or
refuses it. A rule that spawns its module by path (`RUN+=`) with the key is
refused at load, since the module need not honour `ro=1` (`fs_wfs` and
`fs_tmpfs` do not) and would mount writable; so is the key on a pci or acpi
rule, which places no mount.

The backend enforces it. `fs_manager` does not: it checks only that the type's
driver has a read-only mode (the `ro=1` column above) and routes requests to a
read-only mount like any other, so the refusal comes from the one process that
owns the volume. `fs_fat` refuses, when the request arrives and before an op
touches the device, every request that would change the volume -- `WRITE`,
`UNLINK`, `RENAME`, `MKDIR`, `RMDIR`, `SYMLINK`, and an `OPEN` with a writing
access mode, `O_CREAT`, `O_TRUNC` or `O_APPEND` -- with
`WASMOS_ERR_FS_READ_ONLY`; its block layer sends no write and no flush
(`fat_block_t.read_only`). Reads, `STAT`, `READDIR` and a read-only `OPEN` are
served.

`/boot` is read-only: the initfs rule mounts the ESP with `ENV{FSTYPE}="fat"`
and `ENV{RO}="1"`, since
the ESP holds only what the firmware and the kernel read before `/wasmos`
mounts ([42](42-system-volumes-and-search-paths.md), "The Bootstrap Set").

#### Removing a Mount

`FSMGR_IPC_UNMOUNT_REQ` removes one mount, named by the absolute PATH it
occupies — which is what the mount table reports and the only handle a client
has on it. The path travels in a transfer buffer the CLIENT owns
(`arg0` = length, `arg2` = buffer, `arg3` = the client's grant), because a mount
path is not bounded by what an argument word carries.

The refusals define the operation:

- Nothing mounted at that path is `WASMOS_ERR_FS_NO_BACKEND`. A path that merely
  EXISTS inside some other mount is a directory, not a mount.
- `WASMOS_ERR_FS_MOUNT_BUSY` while something still stands in the mount: a deeper
  mount inside it, or an open file on it. `/` is normally unremovable for the
  first reason rather than as a special case, since every other mount is inside
  it. This is a statement about the namespace, not a shortage — it clears when
  whoever is standing there leaves, and is not retryable. A live client whose working
  directory is under the mount counts as well (`fsmgr_mount_busy_reason`); a
  client being released after its process ended does not.

The backend is quiesced before it is dropped — `WASMOS_IPC_SHUTDOWN_REQ` with
`WASMOS_SHUTDOWN_REASON_UNMOUNT`, the same sequence machine shutdown uses — so a
filesystem with dirty state writes it while it still has a block device. A
backend that fails to answer is dropped anyway: the mount is going regardless,
and leaving it in the table would make an unresponsive backend permanent.

A backend ends itself after an unmount's quiesce. For a supervised backend
`fs_manager` waits for that end -- its endpoint ownerless -- and then retracts
the unit (`SUPERVISOR_IPC_RETRACT_REQ`), and answers the client only when the
retraction is answered. The order is what frees the unit's name for the next
mount at the path: the supervisor keeps a retracted unit's name until its
instance has ended, and it has always seen that end first, because the kernel
posts the supervisor's exit notice before it releases the process's endpoints
and the supervisor reads it and the retraction from one queue. A backend that
has not answered the quiesce and ended within 5 s of the unmount is retracted
anyway, which kills it; the unmount is then answered once the supervisor has
answered and the killed backend has ended (5 s more at most), so an immediate
remount still finds the name free. A retraction that cannot be sent is tried
again; one the supervisor refuses answers the unmount with its refusal and
keeps the unit, which the supervisor still holds -- a mount at the path is
then refused as busy. While a unit is held, no other unit may claim its path,
so a second filesystem cannot be placed under a backend that is restarting.

The mount POINT is left in place. It is a directory in the covering filesystem
and belongs to that filesystem, so what becomes visible again is whatever the
covering filesystem holds there — the other half of shadowing.

`mount` and `umount` are utilities under `/system/utils`, not shell built-ins, so
the table always comes from the service that owns it.

Backends do NOT push a registration. `fs_manager` SUBSCRIBES to the `fs.backend`
service class and enumerates it, then opens each provider's channels and PULLS
its identity with `FSMGR_IPC_BACKEND_INFO_REQ` on the control channel (see
Backend Identity below), so the backend set is rebuilt from the registry on
every (re)start and a backend that registers later arrives as a class event.
Both requests to the process manager are answered on the main loop; neither is
waited for. `FS_IPC_READY (0x404)` survives only as a liveness
question a backend answers.

#### Client State

```c
#define FS_CLIENT_CHUNK_CAP 32

typedef struct {
    uint8_t    in_use;
    int32_t    context_id;           /* the key */
    fs_mount_t mount;                /* FS_MOUNT_ROOT (0) or FS_MOUNT_BACKEND (1) */
    int32_t    backend_endpoint;     /* -1 only when nothing is mounted at "/" */
    char       cwd[FSMGR_PATH_MAX];  /* 1024 */
    fsmgr_client_fd_t fds[FSMGR_CLIENT_FD_CAP];  /* 32 open files */
} fs_client_state_t;
```

Client slots are claimed in chunks of `FS_CLIENT_CHUNK_CAP` (32), so the limit is
fs-manager's heap rather than a count. The client state tracks open file
handles and the current working directory for each calling process. Open
handles are forwarded to the appropriate backend; `fs_manager` stores only
the mapping from client handle to backend endpoint and backend-side handle.

Backends are STATELESS about position. `fs_manager` owns the working directory
and rewrites every path into a mount-relative absolute one before forwarding, so
no backend keeps a cwd — `FS_IPC_READDIR` carries the directory to list, and
`FS_IPC_CHDIR` is a client-to-`fs_manager` opcode that no backend ever receives.

That was not always so, and the old arrangement is worth naming because its
shape recurs. Each backend kept a working directory keyed by the endpoint a
request arrived from; since `fs_manager` forwards everything from one reply
endpoint, those per-client tables collapsed to a single entry shared by every
client. `READDIR` named no path, so `fs_manager` had to send a `CHDIR` first to
make the backend's one position the right one — a second round trip per listing,
and a correctness argument that held only because the service handles one request
at a time. The state was redundant with the cwd `fs_manager` already owned; a
path in the request removed it, along with the round trip and the ordering
constraint.

`fs_manager` validates a chdir target with `FS_IPC_STAT_REQ`, which is the whole
of what it needs to know and moves nothing. That makes the STAT reply's mode
load-bearing: it MUST carry the file type bits, not permission bits alone, and a
backend must answer for its own mount root even though nothing on disk describes
it.

The working directory is a full canonical VFS path (`/`, `/wfs`, `/wfs/docs`),
PHYSICAL -- symbolic links resolved (see "Symbolic Links") -- and
`fs_manager` is its sole authority: every client path is resolved against it
before routing, and `FS_IPC_CHDIR` reports the resulting path back to the client
so no second copy of it exists. A spawned process inherits its spawner's path by
copy (`FSMGR_IPC_CLONE_CWD`), which is what makes a relative name mean the same
directory in a child as in its parent. A client whose state names no backend is
at the VFS root; that case is answered by `fs_manager` itself and is never
routed to a guessed backend.

A client's state lives as long as its process. `fs_manager` releases it on
`WASMOS_IPC_HANGUP` (see [Process and IPC](09-process-and-ipc.md)) and reuses
the slot. A child whose directory was copied before it ran is released the same
way, because the process manager watches the child's context
(`ipc_context_watch`) before it sends `FSMGR_IPC_CLONE_CWD`. That is what lets
`umount` refuse a mount a live client is standing in without a dead one ever
pinning it.

The files an ended client left open are closed on their backends, because a
backend's open-file table lives as long as the backend does. The slot is free
at once; each file becomes an induced CLOSE on its backend's control channel,
at most `FSMGR_RELEASE_CLOSES_MAX` (16) in flight per backend and the rest in
that backend's growable queue, so a burst of ended clients never queues the
process manager's requests behind more than 16 of them. A mount with a CLOSE
still owed to it is busy. That works because a backend keys an open file by the
CHANNEL CLIENT's context, `fs_manager`'s, not by the channel the open arrived
on: every channel of `fs_manager` may name a file `fs_manager` opened.

#### Open-File Listing (`lsof`)

Each fd a client holds records the absolute path it was opened as, resolved
against the client's working directory when the open is routed and stored with
the fd when the backend answers. The buffer is allocated the first time an fd
slot holds a file and stays with the slot, because fs-manager's heap never
frees: memory follows the fd slots ever in use, not one path per open. A path
longer than `FSMGR_PATH_MAX` - 1 bytes is kept cut short.

`FSMGR_IPC_LIST_OPEN_REQ` lists them. The caller owns the transfer buffer and
lends it READ|WRITE: a `wasmos_fsmgr_list_open_desc_t` at its start names one
client context or every one, and a cursor; fs-manager overwrites it with
`fsmgr_open_file_t` records (context, fd, path) and answers at once with the
cursor to continue from, 0 when done. A position names a (client slot, fd)
pair and slots never move, so a listing in several answers repeats and skips
nothing open throughout. A released client's files, being closed for a process
that has ended, belong to no slot and are not listed. A caller may list its own files; any
other's need `fs.inspect`. The `lsof` utility maps contexts to processes with
`proc_info_stats`.

#### Deferred Replies

`fs_manager` never waits for a backend. It is below everything that needs a
file: the process manager reads every module it spawns through it, a restarted
driver's included. A wait on a backend is therefore a wait on whoever needs
`fs_manager` to answer -- and a backend can legitimately take arbitrarily long,
as one does that holds a transfer while its disk driver restarts and the
restart's own module read comes through `fs_manager`.

So every request `fs_manager` sends a backend is a RECORD
(`fs_manager_pending.h`) with one SUBMISSION outstanding on the backend's link
(`fs_manager_link.h`), and the service returns to its loop:

- The backend link ([Completion Ports](33-completion-ports.md), "The backend
  link"): per backend endpoint a control channel (the process manager's
  requests and `fs_manager`'s own: BACKEND_INFO, mount points, the unmount
  quiesce, induced CLOSEs), a data channel (channel clients' requests, and the
  resolving STATs of other processes' MOUNT and UNMOUNT), and for sysfs a
  pool of stream channels for READs that may wait without end. The channels
  are opened once per backend endpoint, at its first sighting, with no
  deadline; nothing on them is refusable, so `fs_manager` has no release
  endpoint and no retry timer.
- The main loop parks on the service endpoint, the reply endpoint (the process
  manager's start-up answers and every backend's `WASMOS_IPC_HANGUP`), the
  sysfs owner endpoint, the channel client's doorbell (the backend channels)
  and the channel service's doorbell (the client channels), and polls both
  channel cores every turn. The owner endpoint carries the renders of
  `/sys/mounts` ([sysfs](40-sysfs.md), "Never Blocking"): a read of it is a
  request `fs_manager` routes to sysfs and holds as a record, and sysfs asks
  `fs_manager` for the value, which this loop answers while the record waits.
- A record with a submission outstanding ends only in that submission's
  callback, exactly once: with the backend's completion (the client is
  answered, an OPEN's backend fd becomes a client fd, a CLOSE releases one), or
  with `WASMOS_ERR_FS_BACKEND_IPC` when the channel closed or the backend
  ended. An abort or a step deadline cancels the submission, and the record
  ends in the CANCELLED callback; the backend's late completion is discarded by
  the channel library and reaches no record.
- A request of several steps is one record that submits its next step from its
  callback: `READ_PATH` is an open, a read and a close, and the record carries
  the backend fd and the outcome between them.
- Paths travel in the SQ record (`wasmos_fs_path_req_t`, the mount-relative
  tail after it), and a walk that meets a symbolic link completes with
  `WASMOS_ERR_FS_SYMLINK_REDIRECT` and the target as its result, which
  `fs_manager` receives in its result buffer. A client's buffer is named as
  the request's target by `fs_manager`'s borrow of it (`upstream_borrow`): the
  library reborrows it to the backend once for every request outstanding on
  it, and undoes the reborrow before the last one's callback runs, so the
  client is answered with no grant of `fs_manager`'s beneath its buffer. A
  target overlapping a range one of the client's outstanding requests holds is
  refused `WASMOS_ERR_FS_BUSY`, final.
- A backend's end (its hangup on the reply endpoint) ends every submission on
  its channels, and the backend leaves the namespace; a class REMOVE takes its
  link down the same way. An unmount's quiesce is answered as done regardless,
  since the mount is gone either way. A client's hangup leaves its records in
  flight, because their submissions still end and their targets are still
  reborrowed, but answers nobody; a file opened for an ended client is closed
  again.
- The table has no fixed size. The process manager is recognised by the owner
  of the endpoint it sent from, never by what a request names; its requests
  ride the control channel, are never capped, and draw on 64 records reserved
  for it before the heap. An `FS_IPC_*` request any other process sends as
  plain IPC is answered once, `WASMOS_ERR_FS_NOT_AUTHORIZED` (one send, no
  retry), and takes no record and reaches no backend
  (`fsmgr_pending_ipc_admit`; [Completion Ports](33-completion-ports.md),
  "Plain IPC"). A channel client's READs on sysfs descriptors count against
  `FSMGR_CLIENT_STREAM_READS` (16), the 17th refused
  `WASMOS_ERR_FS_STREAM_LIMIT`. A record the heap cannot supply is refused
  `WASMOS_NOMEM`.
- Every request of the process manager's carries a deadline,
  `FSMGR_PM_REQUEST_TIMEOUT_MS` (15 s, equal to the process manager's own step
  deadline), counted from the turn `fs_manager` takes it and entered in the
  main loop's next deadline. At the deadline the process manager is answered
  `WASMOS_TIMEOUT` and the record is marked answered, and only then is the
  submission cancelled, since the cancel may run its callback inside the call:
  exactly one answer reaches the process manager. An answered record leaves
  the reserve, waits for its submission's callback, and that callback changes
  no client state, except that a late OPEN's backend fd is closed again. A
  timed-out CLOSE frees the process manager's descriptor slot at the
  deadline; one the cancel took out of the channel's backlog never reached
  the backend, so its descriptor becomes an induced CLOSE. The answer frees
  the process manager's place on its reply endpoint
  ([Completion Ports](33-completion-ports.md), "The Process Manager").

Requests `fs_manager` makes of its own accord -- a backend's identity, the
mount points -- are records or submissions too, answered to nobody. A channel
keeps no order, so what must be ordered is chained: a mount's ancestors are
made one MKDIR at a time, each submitted from the previous one's callback, and
the mount is published only after its own mount point is made, so a listing of
its parent answered after MOUNT shows it. An unmount's quiesce is submitted
once the backend's last outstanding request has ended.

The startup registration of `fs.vfs` is the remaining synchronous call, to the
process manager. It precedes the ready signal and any spawn by path, so
nothing can yet be waiting on `fs_manager`.

---

### FS IPC Opcode Table

All filesystem operations use opcodes in the range `0x400–0x4FF`.

The tables omit the `_REQ` suffix of the request names; `abi/opcodes.yaml`
documents each request's arguments.

#### Requests (client → fs_manager → backend)

| Opcode             | Value | Operation                                      |
|--------------------|-------|------------------------------------------------|
| `FS_IPC_OPEN`      | 0x400 | Open a file by path                            |
| `FS_IPC_READ`      | 0x401 | Read bytes from an open file                   |
| `FS_IPC_CLOSE`     | 0x402 | Close an open file handle                      |
| `FS_IPC_STAT`      | 0x403 | Get file metadata (size, type, timestamps)     |
| `FS_IPC_READY`     | 0x404 | Liveness question a backend answers            |
| `FS_IPC_SEEK`      | 0x405 | Set file position                              |
| `FS_IPC_WRITE`     | 0x406 | Write bytes to an open file                    |
| `FS_IPC_UNLINK`    | 0x407 | Remove a file                                  |
| `FS_IPC_MKDIR`     | 0x408 | Create a directory                             |
| `FS_IPC_RMDIR`     | 0x409 | Remove a directory                             |
| `FS_IPC_READDIR`   | 0x410 | Read directory entries                         |
| `FS_IPC_CHDIR`     | 0x412 | Change working directory                       |
| `FS_IPC_READ_APP`  | 0x413 | Retired; range sentinel only (see below)       |
| `FS_IPC_READ_PATH` | 0x414 | Read up to one buffer of a file by path        |
| `FS_IPC_RENAME`    | 0x415 | Rename within one mount                        |
| `FS_IPC_SYMLINK`   | 0x416 | Create a symbolic link                         |
| `FS_IPC_READLINK`  | 0x417 | Read a link's target (client → fs_manager only)|

The `fs_manager` operations carry their own response opcodes rather than
`FS_IPC_RESP`; a refusal is `FS_IPC_ERROR`. All but `BACKEND_INFO`, which
`fs_manager` sends to a backend, are answered by `fs_manager` itself:

| Opcode                     | Request | Response | Operation                                             |
|----------------------------|---------|----------|-------------------------------------------------------|
| `FSMGR_IPC_BACKEND_INFO`   | 0x420   | 0x4A0    | Pull a backend's kind, type, mount path and device    |
| `FSMGR_IPC_CLONE_CWD`      | 0x421   | 0x4A1    | Copy a working directory to a child (process manager) |
| `FSMGR_IPC_QUERY_MOUNTS`   | 0x422   | 0x4A2    | Report the mount table into a buffer                  |
| `FSMGR_IPC_UNMOUNT`        | 0x423   | 0x4A3    | Remove the mount at a path                            |
| `FSMGR_IPC_MOUNT`          | 0x424   | 0x4A4    | Place a filesystem from a descriptor                  |
| `FSMGR_IPC_MOUNT_WAIT`     | 0x425   | 0x4A5    | Answer once a mount exists at a path                  |
| `FSMGR_IPC_LIST_OPEN`      | 0x426   | 0x4A6    | List open files                                       |

`FSMGR_IPC_MOUNT_WAIT` is how kernel init waits for `/wasmos`: the reply is sent
when a backend registers at that path, or at once if one has, and the caller
bounds its own wait.

#### Responses (backend → fs_manager → client)

| Opcode          | Value | Meaning                                     |
|-----------------|-------|---------------------------------------------|
| `FS_IPC_RESP`   | 0x480 | Success reply (carries result data in args) |
| `FS_IPC_SYMLINK_REDIRECT` | 0x482 | A walk met a link (backend → fs_manager only) |
| `FS_IPC_ERROR`  | 0x4FF | Error reply (arg0 = packed `WASMOS_ERR_*`)  |

0x481 was `FS_IPC_STREAM`, a listing four bytes per message; it is retired
(see READDIR below).

---

### Transfer-Buffer Borrow Semantics (owner-push)

Large data transfers (file reads/writes, spawn blob loads) move through the
transfer-buffer **object/owner/borrow** model — the full contract (roles,
grantor/borrower/mapper, lifecycle, ABI) is in
[Transfer Buffers & DMA](12-dma-transfers.md); this section is just how the FS
stack uses it.

The **client owns** the buffer (it holds the lifecycle — it reads the result out
after the call returns). fs-manager is only a **transient borrower** whose
channel library reborrows to the backend; the backend writes/reads the client's
buffer directly.

For a file read/write (`open`/`read`/`write`/`stat`/`unlink`/…), the client:

1. `acquire`s a per-operation buffer (`buffer_id`); for writes it fills it.
2. `borrow`s the fs.vfs endpoint R|W → `b1` (grants fs-manager); one grant is
   reused across a chunk loop (re-granting per chunk would hit `ALREADY_BORROWED`).
3. Sends the request with **`arg2 = buffer_id`, `arg3 = b1`** (the FS op's other
   args are unchanged, e.g. `fd`/`len`/`path_len`).
4. fs-manager submits the request on the routed backend's channel with the
   client's buffer as its target, named by `b1` (`upstream_borrow`). The channel
   library reborrows `b1` to the backend → `b2` on the first request naming the
   buffer, shares `b2` among every request outstanding on it, and unborrows it
   before the last one's callback runs; fs-manager makes no attach, detach or
   unborrow call. A READ's count is the target's capacity. A target of at most
   the channel's `inline_bytes` (256) is no reborrow at all: the result rides
   the CQ slot and the library copies it into the range through `b1`. A WRITE's
   bytes ride the SQ record while 16 + length fits `max_request` (4064), read
   out of the client's buffer, and beyond that the buffer is the target with
   READ.
5. The client reads any result out of its own buffer and `release`s it — the
   release cascade-revokes `b1` (fs-manager never unborrows the client's grant).

No copy through `fs_manager` occurs for a large transfer — the backend writes
straight into the client's buffer. A PATH is the exception: `fs_manager` reads
it out of the client's buffer, joins and normalizes it, and sends the backend
the mount-relative result in the SQ record (`wasmos_fs_path_req_t`), declaring
`FSMGR_PATH_MAX` bytes of result in its own result buffer, where a backend that
meets a symbolic link returns the target (see "Symbolic Links"). An OPEN's
record also names the client the open is for: `opener_context` carries the
client's context, 0 for an open `fs_manager` makes for itself. A backend that serves every
process alike reads only the path; sysfs passes the context to the owner of a
stream ([sysfs](40-sysfs.md), "Owner Streams"). The client's buffer is never
rewritten in place. The kernel PM reads the packages it spawns as such a client
too -- STAT, OPEN, then READs of at most one transfer buffer each -- granting
fs-manager through the kernel core API
([Process Model and IPC](09-process-and-ipc.md), "Deferred Path Reads").
`FS_IPC_READ_PATH` (one-shot read) works the same way. For requests with no
payload (seek, close) `arg2`/`arg3` carry their normal op args and no borrow is
taken.

`FS_IPC_CHDIR` carries its target as a path in the client's buffer, like `OPEN`:
`arg0` = length, `arg2` = buffer id, `arg3` = the grant, a zero length naming the
VFS root. Depth and component length are therefore bounded by the buffer, not by
what fits in four request arguments — a directory name up to a backend's own
maximum (255 bytes for WFS) and an arbitrarily deep path are both expressible.
The reply carries the resolved working directory back in the same buffer, with
its length in `arg1` (`arg0` stays the operation status).

Path-only requests the *kernel* serves from the caller's buffer (spawn paths,
service-register descriptors) need no grant at all -- the process manager
copies out of the caller-owned object with the caller's own authority
(`pm_client_buffer_read`, [Transfer Buffers & DMA](12-dma-transfers.md),
"Copies").

**READDIR** lists the client's working directory into a buffer the client owns
and lends fs-manager WRITE: `arg0` = cursor, `arg1` = capacity, `arg2` = the
buffer, `arg3` = the grant. fs-manager checks that the client lent that buffer
WRITE and that `arg3` is that very grant (`xfer_buffer_lent_borrow`, so a
client cannot name another client's borrow), and submits a
`wasmos_fs_readdir_req_t` (`wasmos_driver_abi.h`) followed by the
mount-relative path, with the client's buffer as the target named by that
grant. The backend writes one line per entry --
the name, "/" for a directory or "/@" for a symbolic link (not followed;
no name contains '/', so neither marker can be mistaken for part of one), a
'\n' -- whole lines only, and answers once:
`arg1` = bytes, `arg2` = entries, `arg3` = the cursor to continue from, 0 once
the directory is listed to its end (`wasmos/fs_listing.h` in C,
`driver.FsListing` in Zig). A listing larger than the buffer takes several
requests, never more than one reply each. A request whose capacity holds not
even the next entry's line is refused `WASMOS_ERR_FS_SPAN_TOO_SMALL`, with
nothing written; a client listing into a buffer of fixed size (libc's
`listdir`, the language ports, keyring) ends the listing there with the lines
it already holds, and reports the refusal only when it holds none. (`FS_IPC_READ_APP` is retired along
with spawn-by-name.)

---

### `fs_fat` Backend

**Source**: `src/drivers/fs/fat/`

Implements FAT12, FAT16 and FAT32 on a block device. On FAT32 the root directory
is an ordinary cluster chain, and `fat_fatent_write` keeps the FSInfo
free-cluster count in step with every allocation and free. Its block server is found through the `block` class,
by the instance the `id=` it was spawned with fingerprints to.

**Bring-up is an op of the reactor, and the driver waits for no answer
outside its `select_wait`.** `initialize` creates the endpoints, reads `id=` and
`mount=`, sends the `block` class subscription and enumeration
(`fat_block_follow`), queues the bring-up op and enters the loop. The op is two
steps: `BLOCK_IPC_IDENTIFY_REQ` (`fat_block_identify`), then the mount
(`fat_geom_mount_step`). Both go through the block layer like any transfer, so
each is completed by `fat_block_complete` and held across a server restart.
The order is the invariant: the descriptor says whether the device is a
partition before its first sector is read, and nothing is claimed or registered
until the op has completed, so the driver never advertises a volume it has not
identified and parsed.

The layer starts without a server. The enumeration's answer, or a later ADD,
naming the disk's instance binds it; a request begun before then is held with
no deadline, since a filesystem may be started before its disk's driver. The
subscription is sent first, so no registration falls between the two
([36](36-partition-manager-and-block-identity.md), "Discovery: subscribe, then
enumerate"). A provider named after it has ended -- its REMOVE and its
successor's ADD still queued -- is not bound, and the request waits for the one
named next. A disk that can never be found -- the enumeration refused, or the
subscription refused and no live server enumerated -- fails the waiting request
and every later one with the process manager's code.

Once the volume is mounted the driver enumerates the `volume` class and sends
`SVC_IPC_REGISTER_DESC_REQ`, both from its control endpoint, where the answers
are matched by request id. The enumeration's answer is what the claim
([37](37-volume-manager.md) §5) is sent on. `PROC_IPC_NOTIFY_READY` goes out
once the registration is accepted, the claim is settled and `fs_manager` has
pulled the backend's identity. A request that reaches the service endpoint
meanwhile queues behind bring-up.

A bring-up failure parks the process and logs the step and its packed code
(`[fat] identify failed mount=<path> err=<code>`, `[fat] mount failed ...`):
the block server's own code when it refused the IDENTIFY,
`WASMOS_ERR_BLOCK_DEV_DESCRIPTOR_MALFORMED` or `_VERSION` for a descriptor the
driver cannot use, `WASMOS_ERR_FS_VOLUME_TOO_LARGE` for a device beyond a 32-bit
LBA, `WASMOS_ERR_FS_BUFFER` or `WASMOS_ERR_FS_IO` when the request could not be
staged or sent.

It follows that server across a restart (`fat_block.h`). When the server ends,
the kernel sends a hangup and the registry sends a
REMOVE. When a new instance registers under the same instance, its ADD rebinds
the layer and lends the new endpoint the request buffer. Before each transfer
an `ipc_peer_await` refuses an ended server's endpoint, and then the queued
class events are read, since they may name the successor. The mount, its open
files and the fs-fat process carry over.

A transfer the ended instance never answered, and one begun while no instance
serves the disk, is **held** and resent to the successor, so a restart is
invisible to the clients of the mount; a transfer is idempotent per LBA, so a
resend of one the ended instance had half done is safe. A held transfer takes
a fresh request id, so a late reply from the ended instance completes nothing,
and a zero-copy read is resent with the client's buffer reborrowed to the
successor. The hold lasts `WASMOS_BLOCK_HOLD_MS` from the server's end
(`abi/constants.yaml`, `block_hold`); a server not back by then is taken to be
gone, and every transfer fails with `WASMOS_ERR_BLOCK_DEV_GONE` until one
registers. fs-wfs (`wfs_block.h`) and the partition manager
([36](36-partition-manager-and-block-identity.md)) hold the same way. Holding
stalls nothing else: fs-manager never waits on a backend (Deferred Replies),
so the restarted driver's own module is read through it meanwhile.

- Supports `OPEN`, `READ`, `SEEK`, `CLOSE`, `STAT`, `READDIR`, `WRITE`, `MKDIR`,
  `UNLINK`, `RMDIR` and `RENAME`. Spawned with `ro=1` it serves the reading
  requests only and refuses the rest `WASMOS_ERR_FS_READ_ONLY` (Read-Only
  Mounts); `/boot` is mounted that way.
- Registers an `fs.backend` class instance once the device has been identified
  and the FAT boot sector read and validated, answers `fs_manager`'s identity
  pull, and then signals readiness.

**Resumable steps** (`fat_co.h`). An op is a stackless coroutine: each
yielding macro records a resume label and places it BEFORE the call that
submits the I/O, so a resumed step calls `fat_block_write`,
`fat_block_flush` or `fat_block_read_direct` a second time. Each submit
function therefore latches its submission (`write_pending`, `flush_pending`,
`direct_pending`) and answers `FAT_R_DONE` on the entry after it completes; a
submit function without that latch submits again on every resume and the op
never finishes. `fat_need_sector` needs no latch because its sector cache
answers the repeat.

**Quiesce.** `WASMOS_IPC_SHUTDOWN_REQ` queues a quiesce op behind every request
already accepted (`fat_accept_shutdown`), so the flush covers all of them. A
halt or reboot is accepted only from the process manager's endpoint and an
unmount only from the mount owner (Backend Trust); from anyone else it is
answered at once and does nothing. The quiesce ops are held outside the client
pool, one per kind, so a pool full of client requests cannot refuse the one
request the shutdown sequence has no failure reply for.

**Name case.** Lookups compare names case-insensitively, as FAT does. A name
fs_fat creates that fits 8.3 is stored uppercase with no long name and no NT
case bits, so a listing returns it in capitals (TODO(#498)). A client that
matches names from a `READDIR` of a FAT volume — a `.wap` suffix, a key file's
hex name — compares them case-insensitively.

---

### `fs_wfs` Backend

**Source**: `src/drivers/fs/wfs/`; on-disk format in
[WFS](../WFS_WASMOS_FILE_SYSTEM.md).

A READ resolves the file's object record once, then reads into the client's
transfer buffer directly. Every run of whole blocks that the file's extents
place contiguously on disk is one block request of up to 64 KiB, which the
block server writes into the client's buffer through fs-manager's grant,
re-lent for the READ (see [Transfer Buffers & DMA](12-dma-transfers.md)). A
partial first or last block, a block read while a journal transaction redirects
reads, a client that talks to the backend without a grant, and a server that
refuses the destination all stage through fs-wfs's own staging transfer
buffer instead, one block per request; that buffer is lent to the block server
like any other destination. The grant follows a restarted block server like every held
transfer (above).

---

### `fs_tmpfs` Backend

**Source**: `src/drivers/fs/tmpfs/` (Zig)

A read-write filesystem held entirely in the backend's own linear memory: a fixed
node table (192 entries) over a block pool that GROWS. Contents are not
persisted.

The pool takes 32 KiB chunks from `memory.grow`, so an instance storing nothing
costs a table of null pointers rather than its whole capacity — which matters
because the mount is per-instance and a system may run several. A chunk is never
moved and never freed, so a block INDEX is stable for the life of the process;
chains and the free scan address blocks by index, never by pointer, and each
chunk carries the chain and allocation metadata for its own blocks so the
bookkeeping grows with the pool. The ceiling is 8 MiB: 256 chunks of 64 blocks
of 512 bytes. 32 files can be open at once, across all clients.

The manifest's `max_memory` MUST exceed `initial_memory`. A module declaring
`min == max` cannot grow at all — `memory.grow` is refused — which is a silent
capacity ceiling rather than an error.

It is a GENERAL in-memory filesystem, not a root-specific one. The mount comes
from the `mount=` startup argument and defaults to `/`, so a second instance
mounted at `/tmp` is another process with another argument and its own separate
contents. Every identity is therefore DERIVED from the mount path rather than
fixed: the `fs.backend` class instance is an FNV-1a fingerprint of it, so two
instances at different paths cannot claim one registry address, and two asked for
the SAME path are refused rather than answering for each other. The service
NAME is derived from the mount path too and the process manager checks it
before the class, so the second instance is answered with `SVC_IPC_ERROR`
carrying `WASMOS_ERR_PROC_PM_SVC_NAME_TAKEN`; a class collision under a
different name gets `WASMOS_ERR_PROC_PM_SVC_CLASS_TAKEN`
(`pm_service_register_refuse`).

- Implements the whole opcode set except the retired `READ_APP`: `OPEN` (with
  `O_CREAT`/`O_TRUNC`/`O_APPEND`), `READ`, `WRITE`, `SEEK`, `CLOSE`, `STAT`,
  `READDIR`, `MKDIR`, `RMDIR`, `UNLINK`, `RENAME`, `SYMLINK`. `CHDIR` and
  `READLINK` never reach a backend.
- Names are case-SENSITIVE, as in WFS; FAT is the outlier. `NAME_MAX` is 255,
  matching `WFS_NAME_MAX` and FAT's long-name limit, so a filename valid on
  another mount is creatable here — the name lives in the node record, so the
  parity costs 255 bytes per node (a 50 KiB table) whether names are long or not.
- Removing or renaming a node with a descriptor open on it is refused: a descriptor holds a node index, so removing it underneath
  one would leave that descriptor addressing a slot the next create reuses.
- Runs as an async service (`async_initialize`). Every operation completes in
  memory with no downstream call, so the root task parks forever on a future
  nothing resolves and the runner's poll is what an idle instance sleeps in.
- The namespace and storage core is a separate module, `fs_tmpfs_store.zig`,
  which depends on nothing in the guest environment except a source of pool
  memory. That source is a seam (`chunk_source`): the driver points it at the
  `memory.grow` arena and `tests/unit/test_fs_tmpfs_store.zig` points it at a
  static array, which is what makes path resolution, chain walking, truncation
  and the namespace rules testable on the host. The IPC layer above it is not
  host-testable and is covered only by a running guest.

**Placed by rule.** A `SUBSYSTEM=="boot"` device-manager rule carries
`ENV{MOUNT}` and `ENV{FSTYPE}`: where the filesystem belongs and what it is. That
is what a filesystem with no backing device needs — it names no device, so
nothing about it implies where it belongs. Two instances are placed this way and
need no disk between them:

- `/home/user` — a mount at DEPTH. `fs_manager` creates `/home` and then
  `/home/user` as ordinary directories in the root filesystem while walking the
  mount path.
- `/wfs/nested` — a mount INSIDE another mount. Its point is created in the WFS
  volume rather than in the root filesystem, which is the other branch of
  `fsmgr_ensure_mount_points`, and it SHADOWS the file the volume already holds
  there (`scripts/wfs/nested/covered.txt`): a path under the point reaches the
  tmpfs, so the covered file is neither listed nor readable while the mount
  stands (`tests/test_wfs_symlinks.py`).

**Why the VFS root wants one.** A mount point has to be a directory somewhere,
and nothing holds one while `/` has no filesystem. The supervisor's bootstrap
sequence therefore starts an instance for `/` between `fs-manager` and
`fs-init`, before any volume mounts, so every later mount point is a directory in a filesystem.

An instance mounted at `/` is what `ls /`, `cd /` and every path naming no other
mount are served by. `tests/test_vfs_root_mount.py` pins that end to end: the
root is reported as `fs-tmpfs`, the mount points are directories in it, `ls` and
`cd` agree about what exists, and a path under a mount still reaches that mount
rather than the root covering it.

### `fs_init` Backend

**Source**: `src/drivers/fs/init/`

A read-only in-memory filesystem used for early boot content before the FAT
volume is available. The bootloader loads the image (`initfs.img` on the ESP) and
passes its address and size in `boot_info_t`; the driver reads entries through
the `initfs_entry_*` host calls.

- Handles `OPEN`, `READ`, `CLOSE`, `STAT`, `READDIR` and `READY` (no `SEEK`).
- Every other opcode, the writes included, is answered `FS_IPC_ERROR` with
  `WASMOS_ERR_FS_UNSUPPORTED`.
- Registers as the `"/init"` mount.

---

### Path Normalization

`fs_manager` normalizes client paths before forwarding:

- Joins a relative path onto the client's working directory, so every routed
  path is absolute (`fsmgr_cwd_join`, unit-tested on the host).
- Resolves `.` and `..` components and collapses redundant slashes. `..` cannot
  escape the VFS root.
- Strips the mount-name prefix from the path before sending to the backend
  (the backend sees a root-relative path).
- Refuses rather than truncates when a result does not fit: a shortened path
  names a different file, which the caller would then open unknowingly.
- Routes the resulting absolute path to the mount whose path is its LONGEST
  prefix on a whole-segment boundary (`route_absolute_path`): `/mnt/usb` is its
  own filesystem inside `/mnt`, `/wfs` does not own `/wfsx`, and `/` prefixes
  every path, so a mount at depth (`/home/user`) or inside another mount
  (`/wfs/nested`) owns everything beneath it. With no root filesystem mounted, a
  path that no mount prefixes is NOT SERVED: the caller reports
  `WASMOS_ERR_FS_NOT_FOUND`.

  **There is no fallback backend, deliberately.** Every mount is named, so a path
  matching none names nothing. Serving such a path from the boot volume made
  `/system/utils/ip` resolve as a second name for `/wasmos/system/utils/ip`, and the
  alias appeared in no listing — `ls /` enumerates mounts, `/system` was not among
  them, and `cd /system` succeeded anyway. Nothing in the system emitted such a
  path: the CLI's `PATH` is `/wasmos/apps:/wasmos/system/services:/wasmos/system/drivers:/wasmos/system/utils`
  (with `/examples/hello:/examples/apps:/examples/probes` after it where the
  examples volume is built),
  the device-manager rule roots are `/init/…` and `/boot/…`, and a full boot never
  reached the fallback. Its only population was paths typed by hand.

  A second fallback of the same shape, keyed on the CLIENT rather than the path,
  had already shipped and hidden broken working-directory inheritance for as long
  as there was a single non-root mount: a relative name typed in `/wfs` was handed
  to the FAT driver, which answered NOT_FOUND, and the driver holding the file was
  never asked (`resolve_backend_for_state`).

  The distinction that carries the weight is ABSOLUTE vs relative, not routed vs
  unrouted. Routing is reached only after a name has been joined onto the client's
  working directory, so "no mount matched" is a statement about the PATH and never
  about the client.

  Once a root filesystem is mounted, every absolute path routes somewhere and
  "not served" is reachable only on a system with nothing at `/`. The root is not
  a fallback: it is an ordinary mount that happens to prefix every path, which is
  why it cannot reintroduce the aliasing above — a path served by the root
  filesystem is a path IN the root filesystem, and appears in its listing.

### Symbolic Links

A symbolic link is a directory entry of its own type holding target text. The
backend that stores it keeps the text verbatim, never interprets it, and NEVER
follows it: a backend sees only its own mount, so it can follow neither an
absolute target, nor a relative one that climbs out of the mount, nor one that
crosses a mount point inside its own filesystem. Only `fs_manager` follows
links, which is what lets a link lead from one filesystem into another.

**Redirect.** A backend whose walk of a request's path meets a link stops there
and answers `FS_IPC_SYMLINK_REDIRECT` instead of the request's reply: `arg0` =
bytes of the mount-relative path consumed up to and including the link's name,
`arg1` = the target's length, `arg2` = which path was walked (0; 1 for RENAME's
destination). The target is written at offset 0 of the request's path buffer,
which is `fs_manager`'s (see "Transfer-Buffer Borrow Semantics"); a client's
buffer is sized to its path and could not hold a longer target.
`fs_manager` splices the target into the path the request record carries
(`fsmgr_symlink_splice`, unit-tested on the host), normalizes the result, routes
it again -- possibly to another mount -- and sends the request once more as the
next step of the same record, with a fresh request id.

- An absolute target replaces everything up to and including the link; it is a
  VFS path, not a path in the link's own mount, so a volume mounted elsewhere
  sees its absolute links point elsewhere, as on Linux.
- A relative target is joined onto the link's directory.
- `..` is LEXICAL: `/a/l/..` is `/a` whatever `l` names (Plan 9 style).
  `fs_manager` resolves `..` before routing, so it never sees what a link
  resolved to. This differs from POSIX only for `..` straight after a link.
- A trailing slash is dropped by normalization like any redundant slash, so it
  does not force a final link to be followed: `lstat("l/")` reports the link
  and `unlink("l/")` removes it, where POSIX would resolve through it.
- At `FSMGR_SYMLINK_HOPS` (40) redirects the request fails with
  `WASMOS_ERR_FS_SYMLINK_LOOP`. A result longer than `FSMGR_PATH_MAX` (1024) is
  refused, never truncated. An empty target is NOT_FOUND.

**Follow or not.** Every intermediate component is followed. The final one is
followed by OPEN, STAT, READ_PATH and CHDIR, unless the request carries
`FS_PATH_NOFOLLOW` (0x20000; OPEN and STAT only, in `arg1`). Under it STAT
reports the link itself -- `S_IFLNK | 0777`, the target's length as size -- and
OPEN refuses it with `WASMOS_ERR_FS_IS_SYMLINK`. UNLINK, RMDIR, MKDIR, RENAME and
SYMLINK act on a final link itself and carry no flag: `unlink` removes the link,
`rename` moves it, MKDIR or SYMLINK over one is EXISTS. RENAME refuses two
mounts (TRANSLATE) by the mounts its paths RESOLVE onto, as Linux's `EXDEV`
does: both are resolved first -- each STATed under `FS_PATH_NOFOLLOW`,
following every component but the last; a missing source is NOT_FOUND -- and
the RENAME is sent once both are; a link made in between is followed on the
resend, and refused there if it leads onto another mount.

**Resolution.** A path `fs_manager` must act on itself is resolved one way: a
STAT sent as a path request (`pending_resolve`), whose redirects are followed
like any request's. Once it is answered the record's path is PHYSICAL -- as far
as it exists, when the answer is NOT_FOUND. CHDIR, READLINK, MOUNT, UNMOUNT and
RENAME resolve this way.

**Mounts.** MOUNT resolves its path, following every link, and places the mount
on the physical directory, so a lookup through the link -- which always follows
it -- arrives at the mount; a path that does not exist yet resolves as far as it
exists and the mount point is made there, and a target that is not a directory
is NOT_DIR. UNMOUNT matches its path as written first, so a mount whose backend
no longer answers is removed by its own path, and otherwise resolves it, so a
mount is named through a link as it is reached through one. A mount point's
MKDIR is a path request routed through the point's parent, following links.

**Operations.** `FS_IPC_SYMLINK_REQ` carries the link path and the target in one
buffer, as RENAME does; the target need not exist. `FS_IPC_READLINK_REQ` is
answered by `fs_manager` alone: it sends a following STAT, and a redirect for
the path's final component IS the target, copied into the client's buffer
(lent WRITE); a STAT answered normally means the path is not a link
(`WASMOS_ERR_FS_NOT_SYMLINK`). No backend implements READLINK. Links carry no
permissions.

**Working directory.** `fs_manager` keeps the PHYSICAL directory: CHDIR follows
every link and commits, and reports back, the resolved path. A program's
relative path is joined onto that, so `../f` from a directory reached through a
link names a sibling of the link's TARGET, as on Linux, and retargeting or
removing the link does not move anyone standing behind it. The shell keeps the
LOGICAL path the user walked, as POSIX shells keep `$PWD`: `cd` joins onto it
lexically and sends the absolute result, so `cd l; cd ..` returns to the link's
directory; `pwd` shows the logical path and `pwd -P` the physical one
(`src/services/cli/cli_path.c`).

**Per filesystem.** tmpfs stores a link as a node whose data is the target.
WFS stores it as an object of type `WFS_TYPE_SYMLINK` whose content is the
target, inline in the record up to 144 bytes and in extents beyond, created in
one journal transaction with its directory record; SYMLINK accepts a target
up to `FSMGR_PATH_MAX` (1024) bytes
(`docs/WFS_WASMOS_FILE_SYSTEM.md` §20); its walk stops at a link and reports how
much of the path it consumed (`wfs_path.h`), and the host `mkfs_wfs` records a
host symlink as one. A link into `/wfs/nested` therefore reaches the tmpfs
mounted there rather than the directory WFS holds under it.
FAT has no on-disk link type and its volumes are read by firmware and other
systems, so it answers SYMLINK with `WASMOS_ERR_FS_UNSUPPORTED`, as initfs does;
an opt-in emulation is #625.

**Graphical views.** The explorer, the file chooser and the desktop show a link
as what it leads to: once a listing is in, each `/@` entry is STATed, following
it, before the listing shows; a link to a directory sorts and opens as a folder
(fs-manager's CHDIR moves to the physical directory it names), any other -- one
that leads nowhere included -- as a file. Each carries the link arrow
(`UI_BADGE_LINK`, `libui_text.h`) over the bottom-left corner of its icon. The
explorer's folder tree lists a directory's own folders only.

### Backend Identity

A backend reports two independent things in `FSMGR_IPC_BACKEND_INFO_RESP`, and
conflating them mislabels every mount:

- `kind` (`arg0`) is `FSMGR_BACKEND_BLOCK` or `FSMGR_BACKEND_PSEUDO`. It separates a
  backend served from a block device from one served from anything else
  (initfs, tmpfs, sysfs), and carries **no filesystem
  identity** — every block-backed backend reports the same value whatever it
  mounts.
- `fs_type` (`arg1`) is the `FS_TYPE_*` the backend serves, and is the only field
  that answers "which filesystem". `FS_TYPE_UNKNOWN` means the backend named
  nothing, and is reported as such rather than guessed at.

A backend whose reported mount path is EMPTY, or carries a `.` or `..`
component, is not registered (`fsmgr_mount_path_from_reported`): no path routes to
it, so registering it would occupy a slot that serves nothing. A report of only
slashes normalizes to `/`, which is the root mount.

`mount` names a filesystem from `fs_type` alone (`fsmgr_backend_fs_name`, one
lookup row per type). Deriving it from `kind` reports every mounted volume as
FAT.

A backend that sits on no block device names itself the same way: initfs reports
`FS_TYPE_INITFS` and tmpfs reports `FS_TYPE_TMPFS`, so `FS_TYPE_*` is the single
namespace for "which filesystem"
rather than a probe-result enum with pseudo-filesystems handled beside it. sysfs
([sysfs](40-sysfs.md)) is likewise `FS_TYPE_SYSFS` in `abi/constants.yaml` plus a
lookup row, with no branch at any call site. There is no devfs: a device is a
service endpoint, not a file. Such a value is meaningless in a
`SUBSYSTEM=="volume"` rule -- a volume is a formatted block device, so a rule
spelling one could never match, and the rule parser does not accept one.

`READDIR` reaches a backend with the directory it lists named in the request:
`fs_manager` resolves the client's working directory to a mount-relative path
and puts it in the SQ record after the request's descriptor, since the
client's request names no path. No `CHDIR` precedes it, because a backend
cannot tell two clients apart and so keeps no directory for either.

#### Backend Trust

A backend serves filesystem requests to `fs_manager` alone (#690). It learns
`fs_manager`'s context by resolving the service name `fs.vfs`, through a
service watch or a hand-off, never synchronously
(`src/drivers/fs/common/fs_backend_trust.h`, shared by the C backends and,
through `driver.zig`'s `mayServe`, the Zig ones):

- **Channels.** The `fs.vfs` holder's channel offers are admitted to the
  backend's owner reserve: 3 channels (control, data and one spare), sysfs 19
  (16 stream channels more); every other context shares a pool of 2
  channels.
  A non-holder's channel is served BACKEND_INFO only, answered and naming
  nobody; every other request completes `WASMOS_ERR_FS_NOT_AUTHORIZED`
  (`fsbt_may_serve`, user decision D-j). A request or offer that arrives
  while `fs.vfs` is unbound waits (`WASMOS_SYS_CHAN_DEFER`) and is judged
  when the name binds ([Completion Channels](33-completion-ports.md), "What a
  backend believes, and from whom").
- **The mount owner** is the context whose BACKEND_INFO the backend answered
  as the holder's. The UNMOUNT quiesce is honoured only from it; from anyone
  else it completes `WASMOS_ERR_FS_NOT_AUTHORIZED` and changes nothing.
- **The opener.** An OPEN's `opener_context` is believed only from the
  holder; from anyone else it reads as 0.
- **Plain IPC.** Backends serve `FS_IPC_*` requests only on their channels,
  to `fs_manager`. An `FS_IPC_*` request that arrives as a plain IPC message
  is answered once, `WASMOS_ERR_FS_UNSUPPORTED` (one send, no retry), from
  any sender. Plain IPC left at a backend is the process manager's halt and
  reboot SHUTDOWN, class events, block traffic, volume claims and the
  `fs.vfs` lookup answer.

---

### Structural Invariants

1. **`fs_manager` never waits on a backend.** Every request to one is a record
   completed by its answer (Deferred Replies); the service loop is always free to
   serve the next request, the process manager's module reads included.

2. **Backend discovery is dynamic and PULL-based.** `fs_manager` subscribes to
   the `fs.backend` class and enumerates it, then pulls each provider's identity.
   It registers its own name and signals readiness BEFORE discovery, because the
   providers are peers that may still be starting and blocking readiness on them
   would deadlock the boot sequence.

3. **Path routing is longest-prefix over mount PATHS, on whole segments**
   (`fsmgr_route_path_for_mounts`). A mount is an absolute canonical path, the
   owner of a request is the longest such path prefixing it, and a match must end
   at a segment boundary so `/wfs` does not own `/wfsx`. `/` prefixes everything,
   so the root filesystem is the owner of last resort rather than a case of its
   own, and a mount at `/mnt/usb` needs no special handling — it simply outranks
   `/mnt`.

4. **`FS_IPC_READ_APP` is retired.** PM spawn reads packages with the ordinary
   STAT/OPEN/READ client protocol (see `process_manager_spawn.c`);
   `FS_IPC_READ_APP_REQ` (0x413) survives only as a range sentinel and has no
   live handler.

   `FS_IPC_READ_PATH` is a single open, read and close: it returns at most one
   transfer buffer (or the client's smaller capacity) and reports a longer file
   as a successful read of its first bytes, and an empty file as a successful
   read of 0 bytes (`reply[0]` 0). A backend that reports more bytes than the
   capacity is answered `WASMOS_ERR_FS_RANGE` (`fs_manager_read_path.h`).
   net-stack, keyring, vt and device-manager send it on an fs channel
   ([Completion Ports](33-completion-ports.md)), where `result_max` bounds it;
   as plain IPC it is refused like every `FS_IPC_*` request from a process
   other than the process manager, which never sends it.
   TODO(#152): READ_PATH still truncates a file longer than one transfer
   buffer (or the request's `result_max`) without an error; its callers move
   to STAT/OPEN/READ/CLOSE, and it is retired with `fs_manager`'s
   `FSMGR_STEP_READ_PATH_*` steps.

5. **`fs_manager` is the sole client-facing endpoint.** Services never talk
   directly to `fs_fat` or `fs_init`. All FS traffic goes through
   `fs_manager`, which provides uniform path normalization and backend
   multiplexing regardless of which physical volume holds the file.

6. **One request, one answer.** Every FS request is answered with exactly one
   `FS_IPC_RESP` or `FS_IPC_ERROR`. Data that does not fit the answer's words
   goes into a buffer the client owns, in chunks the client asks for, never
   as a message per piece: a client's endpoint holds 32 messages, and a burst
   of them filled it until the ones that met it full were dropped (#406).
