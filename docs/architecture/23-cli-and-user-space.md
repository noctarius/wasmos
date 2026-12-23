## CLI and User Space

> **Documentation status: Implemented reference.** Everything described here is
> implemented.

This document describes the WASMOS interactive shell: its phase state machine,
command set, environment model, IPC sequences for process execution, VT
integration, keyboard input handling, and the script runner. The CLI is
implemented in `src/services/cli/`: `cli.c`, its constants in `cli_types.h`,
lexical path joining in `cli_path.c` and listing order in `cli_ls_order.c`. The
app registry, which the shell's `pkg` tool talks to, is described here too.

---

### Manifest and Entry Point

The CLI is packaged as a WASMOS-APP service. Its `linker.metadata` manifest
declares:

| Field        | Value                                   |
|--------------|-----------------------------------------|
| Name         | `cli`                                   |
| Entry export | `initialize`                            |
| Kind         | `service`                               |
| Capabilities | `system.control` (`halt`, `reboot`); `svc.control`, `keyring.admin`, `apps.install` and `fs.inspect`, held so that `svc`, `trust`, `pkg` and `lsof` start from the shell (doc 10, "Signed Packages") |
| `wants_tty`  | `true` (PM allocates a controlling TTY) |
| `[deps]`     | needs `fs.vfs`; wants `vt`, `devmgr.query` |
| Memory       | `stack_pages` 16, `heap_pages` 16; `[link]` `stack_size` 8192, `initial_memory` = `max_memory` = 131072 |

The `initialize` entry takes no arguments: the entry-argument mechanism is
retired, nothing in the container carries one, and the declared signature must
stay empty because wasm3 rejects a call whose argument count does not match it.
At runtime the CLI reads its startup values from the spawn-info buffer:

```c
WASMOS_WASM_EXPORT int32_t initialize(void)
{
    int32_t proc_endpoint = wasmos_startup_proc_endpoint();  // from spawn-info
    int32_t home_tty_arg  = wasmos_startup_tty();            // TTY from wants_tty alloc
    /* ... */
}
```

`home_tty_arg` is the vt slot the CLI attaches to: the slot its spawner pinned
it to, or the one the PM allocated because `wants_tty` is set. It is any slot
number the vt holds -- a fixed console `vt-1..vt-3` or a pseudo slot past them
(see "On a Pseudo Slot" below); 0 means none and falls back to vt-1.

The entry function never returns; it drives an infinite dispatch loop over the
phase state machine.

---

### Constants

Sizing constants, from `cli_types.h` unless noted:

| Constant               | Value | Meaning                                      |
|------------------------|-------|----------------------------------------------|
| `CLI_HISTORY_MAX`      | 8     | History ring size (entries)                  |
| `CLI_ENV_NAME_MAX`     | 24    | Maximum env var name length including NUL    |
| `CLI_ENV_VALUE_MAX`    | 96    | Maximum env var value length including NUL   |
| `CLI_PATH_MAX`         | 1024  | Working-directory path including NUL (fs-manager's `FSMGR_PATH_MAX`) |
| `CLI_VT_SEND_RETRIES`  | 16384 | Yield-and-retry rounds for the writer registration send |
| `CLI_REQ_SEND_RETRIES` | 8192  | Yield-and-retry rounds for FS/proc request sends |
| `CLI_VT_RESP_RETRIES`  | 4096  | Rounds waiting for a VT response, each parked up to `CLI_VT_WAIT_MS` |
| `CLI_VT_WAIT_MS` (`cli.c`)     | 20    | Longest single park for a VT reply, ms |
| `CLI_IDLE_WAIT_MS` (`cli.c`)   | 1000  | Idle park backstop, ms                 |
| `CLI_PEER_AWAIT_MS` (`cli.c`)  | 30000 | How long bring-up waits for each peer, ms |
| `CLI_PEER_WAIT_MS` (`cli.c`)   | 100   | Park bound while awaiting peers, ms    |
| `CLI_ARG_LIST_MAX` (`cli.c`)   | 352   | A command line as an argument list, bytes |
| `CLI_LS_POOL_BYTES`, `CLI_LS_MAX_ENTRIES` (`cli.c`) | 4096, 192 | Largest listing `ls` sorts |

The line buffer is a fixed 128-byte array (`g_line[128]`); a line that reaches
127 characters is discarded. The working directory is held twice, each
`CLI_PATH_MAX` bytes and initialized to `"/"`: `g_cwd` as the user walked it,
symbolic links unresolved, and `g_cwd_phys` as fs-manager resolved it. A resolved
program path holds at most 95 characters.

---

### Phase State Machine

The main loop dispatches on a single `cli_phase_t` variable:

```
CLI_PHASE_INIT (0)
  │  set default env, create endpoints, send PROC_IPC_NOTIFY_READY,
  │  start awaiting fs.vfs, devmgr.query and vt by name
  ▼
CLI_PHASE_AWAIT_PEERS (1)
  │  until each peer registered or CLI_PEER_AWAIT_MS passed
  │  then: register as VT writer, set raw input mode, print the banner
  ▼
CLI_PHASE_PROMPT (2)
  │  emit "<cwd> wamos> " prompt
  ▼
CLI_PHASE_READ (3)
  │  read one character per iteration; assemble line
  │  on \r/\n: invoke cli_handle_line()
  │    → returns 0 (synchronous command) → back to PROMPT
  │    → returns 1 (async IPC command) → advance to WAIT_IPC
  ▼
CLI_PHASE_WAIT_IPC (4)
  │  blocking receive (wasmos_ipc_recv_message) on the reply endpoint
  │  on a listing chunk that is not the last: ask for the next, stay in WAIT_IPC
  │  on final response: clear pending state, back to PROMPT
  ▼
CLI_PHASE_FAILED (5) — stall loop, no recovery
```

A peer that does not register in time stays unresolved (-1): commands that need
it fail. READY is sent before any peer is awaited, because the spawner waiting
for it may be what starts that peer.

The `PENDING_*` enum tracks which async operation is in flight during
`WAIT_IPC`:

| Pending state      | Triggered by                   | Resolution                         |
|--------------------|--------------------------------|------------------------------------|
| `PENDING_NONE`     | —                              | —                                  |
| `PENDING_LIST`     | `ls`                           | listing chunks → print entries     |
| `PENDING_CD`       | `cd`                           | FS_IPC_RESP → update `g_cwd`, `g_cwd_phys` |
| `PENDING_EXEC`     | exec fallthrough               | PROC_IPC_RESP → pid → PENDING_WAIT |
| `PENDING_WAIT`     | foreground process wait        | PROC_IPC_RESP → exit code → `$?`   |
| `PENDING_SPAWN`    | `spawn`                        | PROC_IPC_RESP → back to PROMPT     |
| `PENDING_LS_LINK`  | a symbolic link while `ls` prints | FS_IPC_RESP → print its target, go on printing |

---

### Environment Model

The CLI maintains a singly-linked list of `cli_env_var_t` nodes rooted at
`g_env`:

```c
typedef struct cli_env_var {
    char             name[CLI_ENV_NAME_MAX];   /* 24 bytes */
    char             value[CLI_ENV_VALUE_MAX];  /* 96 bytes */
    uint8_t          is_export;
    struct cli_env_var *next;
} cli_env_var_t;
```

Variables are stored by value; no hash table, no fixed count. Lookup and
update walk the list linearly. A local and an exported variable of one name are
separate entries, and lookup prefers the local one. A name or value that does not
fit is refused, except that a value given to `set` or `export` is cut to 95
characters.

**Default environment** initialized at startup:

| Name   | Value                                                                      | Exported |
|--------|----------------------------------------------------------------------------|----------|
| `PATH` | `/boot/apps:/boot/examples:/boot/system/services:/boot/system/drivers:/boot/system/utils` | yes      |
| `PWD`  | `/`; follows `g_cwd` after each `cd`, unset when the path exceeds 95 characters | yes      |
| `?`    | `0`                                                                        | no       |

#### Variable Commands

| Command                  | Effect                                                          |
|--------------------------|-----------------------------------------------------------------|
| `set VAR=<value>`        | Write or update a local (non-exported) variable                 |
| `export VAR=<value>`     | Write or update an exported variable                            |
| `export VAR=`, `set VAR=` | Delete the exported or local variable (empty value removes the entry) |
| `echo ${VAR}`            | Expand variable in output (two-pass: pre-expand then tokenize)  |

`is_export=1` marks variables that child script scopes inherit.
`is_export=0` variables are locals and never cross scope boundaries.

#### `$?` — Exit Status

`$?` is a local variable holding the most recent exit code:
- Set to `"0"` when a service or driver starts successfully (PM has sent
  `NOTIFY_READY` before the spawn reply arrives).
- Set to the decimal exit code string when a foreground application exits.
- Set to `"-1"` when the PM accepted the spawn but the wait for the process could
  not be requested.
- Not modified by a command that could not be resolved, by a spawn the PM refused
  (which prints `exec failed: <reason>`), or by `spawn` (detached background
  invocations).

---

### Command Reference

Command matching is case-insensitive. `line_eq_ci` tests for an exact match;
`line_starts_with_ci` tests for a prefix. Commands are evaluated in declaration
order; the first match wins.

#### Informational

| Command     | Implementation               | Notes                                                   |
|-------------|------------------------------|---------------------------------------------------------|
| `help`      | inline `console_write`       | Lists all commands on one line                          |
| `kmaps`     | `wasmos_kmap_dump()`         | Dumps active kernel memory mappings to the kernel log   |
| `kmaps all` | `wasmos_kmap_dump_all()`     | Includes all process address spaces                     |
| `pwd [-L\|-P]` | inline                    | Prints `g_cwd`; `-P` prints `g_cwd_phys`                |

Everything else is a program. The standalone tools (`src/utils/`: `ps`, `cat`,
`mount`, `lsipc`, `lsof`, `pkg`, `svc`, and others) are installed in the ESP at
`system/utils/<name>.wap` and run by name, since `/boot/system/utils` is on the
default `PATH`. The behavior of some is documented below.

#### `ps` Output Format (standalone `ps` tool)

```
processes: <count> (run <n>, ready <n>, blk <n>, zmb <n>)
sched: ticks <n>
 pid ppid state runtime  thr/live  cpu linmem(bytes) kstack(bytes) kmem(bytes)  mem(bytes) cpu(ticks) name
...
```

`ps [--human|-h] [tree|all]`: the flag may appear anywhere and prints the
memory columns in binary units (`ls -h` style: `88K`, `1.5M`, header without
`(bytes)`); the first non-flag argument selects the listing.

The total is the kernel's process count; the per-state figures count the
listed rows (`unk` rows are in the total only). State values: `ready` (1), `run` (2), `blk` (3), `zmb` (4), `unk` (else). For a
live process the state describes its threads: `run` if one is dispatched,
`ready` if one is runnable, otherwise `blk` -- a service parked in its receive
loop reads `blk`.

Memory columns are committed memory (every committed page is backed; there is
no swap): `linmem` the guest linear memory the WASM runtime committed -- under
WARP grown pages are committed on first access, so a `memory.grow` alone does
not move it; `kstack` the kernel stacks of the process's threads; `kmem` every
other kernel allocation held for it (the runtime's allocations made while bound
to the pid -- executable code, module state, compiler scratch -- its package
image, a native driver's image; a WARP module running without a linear-memory
slot shows its linear memory here); `mem` the sum. Page tables are not counted
(#511).

The `ps tree` view prints a DFS-ordered hierarchy with 2-space indentation per
depth level; maximum depth is 16.

Per-process data is collected via `wasmos_proc_info_stats(index, name_ptr,
name_size, parent_ptr, stats_ptr)`, which fills `wasmos_proc_stats_t`
(`src/libc/include/wasmos/api.h`, 80 bytes):

```c
typedef struct {
    uint32_t state;
    uint32_t block_reason;
    char runtime_tag[8];
    uint32_t thread_count;
    uint32_t live_thread_count;
    uint32_t current_tid;
    uint32_t context_id;
    uint64_t cpu_ticks;
    uint64_t linmem_bytes;
    uint64_t thread_kstack_total_bytes;
    uint64_t runtime_bytes;
    uint64_t mem_total_bytes;
    uint32_t last_cpu;
} wasmos_proc_stats_t;
```

`runtime_tag` is an 8-byte, NUL-padded runtime label. Package-backed processes
report the resolved subsystem runtime (`WASM3`, `WARP`, or `NATIVE` today),
while internal kernel-managed processes use `KERNEL`.

#### `lsipc` (standalone tool)

`lsipc` lists IPC endpoints; `lsipc <pid>` lists only the endpoints process
`<pid>` owns, and names an unknown pid (`lsipc: no process <pid>`, exit 1).

```
EP      PID NAME                     KIND  QUEUED WAIT SEL REFUSED PEERS
5        11 process-manager          msg        0    0 yes       0    75
        -> 157      53 cli
...
<n> endpoint(s)
```

One line per endpoint, in id order: owner, kind (`msg` or `note`), queued
messages (a notification endpoint's count), blocked receivers, whether a select
set watches it, sends refused on a full queue, and its peer count. The peers
listed under it are the live endpoints it has sent to -- the kernel's record of
whom to tell when it ends (`WASMOS_IPC_HANGUP`, doc 09), so a reply endpoint
lists every client it answered that still exists. A peer that ends between two
calls prints as `(gone)`.

The data comes from two host calls, not a service: `ipc_endpoint_next(after,
pid, out)` returns the next endpoint after `after` (in id order, optionally one
process's) as a `wasmos_ipc_endpoint_info_t`, and `ipc_endpoint_contacts(endpoint,
start, out, len)` pages through its peers. Each record is consistent with itself
but the listing is a sequence of snapshots.

#### `lsof` (standalone tool)

`lsof` lists every process's open files; `lsof <pid>` lists one process's, and
names an unknown pid (`lsof: no process <pid>`, exit 1).

```
  PID NAME                   FD PATH
   45 logger                  3 /var/log/messages
<n> open file(s)
```

The listing is fs-manager's (`FSMGR_IPC_LIST_OPEN_REQ`, doc 18): the path is
the absolute one each file was opened as. `lsof` holds `fs.inspect`, which
another process's files need, and the console shell holds it to start `lsof`.

#### Directory Navigation

`cd <path>` and `cd -L <path>` join the path lexically onto `g_cwd`
(`cli_path_join`), so `..` returns through a symbolic link the way it came;
`cd -P <path>` sends the path as typed. The CLI stages the target in a transfer
buffer, grants the FS manager
`READ|WRITE` over it, and sends one `FS_IPC_CHDIR_REQ` (`arg0` = length,
`arg2` = buffer id, `arg3` = the grant) → `PENDING_CD`. One request serves every
path: depth and component length are bounded by the buffer, not by what fits in
the four argument words.

The FS manager owns the physical working directory. It resolves the target, links
included, and writes the resulting path back into the same buffer with its length
in `arg1`; the CLI keeps that in `g_cwd_phys` and commits the joined path (for
`cd -P`, the physical one) to `g_cwd` only then, so a refused `cd` changes
nothing. An answer it cannot read puts the shell at `/` (doc 18, "Symbolic
Links").

#### File Listing and Reading

`ls` lends fs-manager a transfer buffer the CLI owns and sends
`FS_IPC_READDIR_REQ` (0x410), entering `PENDING_LIST`. Each answer says how many
bytes of the listing are in the buffer and the cursor of the next chunk; the CLI
collects them, asks for the next chunk until the cursor is 0, and then prints
the entries sorted, case-insensitively (doc 18, READDIR). A symbolic link prints
as `name@ -> target`, its target asked for with `FS_IPC_READLINK_REQ` through the
same buffer. A directory larger than the sort buffer prints in on-disk order
after a note that says so. `ls` takes no argument.

`cat <path>` is a standalone tool, not a CLI built-in. It reads through libc,
which routes through the `fs.vfs` endpoint.

#### TTY Switching

`tty <0-3>` calls `cli_switch_tty(tty, 1, &err)`, which sends
`VT_IPC_SWITCH_TTY` with the target TTY number and waits up to
`CLI_VT_RESP_RETRIES` rounds for a `VT_IPC_RESP`. Switching to TTY 0 prints
`"switched to tty0 (system console)"`.

`tty -s <1-3>` calls `cli_bind_serial_tty`, which sends `VT_IPC_BIND_SERIAL_REQ`:
the serial console moves to that slot and the visible slot does not change (doc
19). The vt refuses slot 0.

#### Scripting

| Command            | Scope semantics                                          |
|--------------------|----------------------------------------------------------|
| `script <file>`    | Child snapshot: only exported vars are cloned into the   |
|                    | script's scope; mutations do not propagate back          |
| `source <file>`    | Current scope: locals + exports cloned; mutations        |
| `. <file>`         | written back to CLI env after the script exits           |

Both modes use the same `wasmos_script_run()` call via callback ops:

| Callback      | Maps to                                            |
|---------------|----------------------------------------------------|
| `on_start`    | `cli_spawn_exec_path` (no-wait)                    |
| `on_spawn`    | `cli_spawn_exec_path` (no-wait)                    |
| `on_exec`     | `cli_spawn_exec_path` + `cli_wait_for_pid_exit`    |
| `on_wait_svc` | `wasmos_sys_svc_lookup_retry` (up to 256 attempts) |
| `on_echo`     | `console_write` + newline                          |
| `on_echo_ex`  | `console_write` + optional newline                 |
| `on_export`   | no-op (exports handled by script state)            |

#### Environment Commands

`export VAR=value` — sets `is_export=1`. Empty value deletes the variable.

`set VAR=value` — sets `is_export=0`. Useful for locals that should not
propagate to scripts.

`echo [-n] [-e|-E] [--] [text|${VAR}...]` — two-phase expansion:
1. `${VAR}` references in the raw expression are expanded before flag parsing.
2. Tokens are parsed with single-quote and double-quote support, backslash
   escaping (only active inside double-quotes or unquoted text), and
   `-e`/`-E` escape mode toggling (`\n`, `\t`, `\r`, etc.). Unterminated
   quotes return an error.

#### System Commands

`halt` calls `wasmos_system_halt()`. `reboot` calls `wasmos_system_reboot()`.
`exit` ends the shell on a pseudo slot only (see "On a Pseudo Slot").

---

### Process Execution

#### Path Resolution

The CLI resolves executable paths through `cli_resolve_exec_path()`:

1. Take the first argument of the line's argument list (`cli_split_command`)
   as the program name.
2. Convert any backslash to forward-slash in the extracted name.
3. Append `.wap` if the name does not already end with `.wap`.
4. If the name is an absolute path (`/`-prefixed), use it directly.
5. If the name contains no `/`, search `PATH` directories in order:
   - Split `PATH` on `:`.
   - For each segment, try `open(<segment>/<name>)`. First success wins.
   - If `PATH` exhausted, try `<cwd>/<name>`.
   - If nothing was found, print `no such command found: <cmd>` when every probe
     answered `fs.NOT_FOUND`, else `could not look up <cmd>: <domain>/<code>`
     with the first other failure.
6. If the name contains `/` but is not absolute, combine with `g_cwd`.

The rest of the list is the process's arguments. The line becomes the list
through `wasmos_args_from_text` (`wasmos/args.h`): spaces separate, `"..."`
and `'...'` quote, and `\` escapes the next character, so `grep a\.b` passes
`a.b` and `grep 'a\.b'` passes `a\.b`.

#### Foreground Execution (exec fallthrough)

Any command that is not a built-in falls through to foreground execution:

```
1. cli_split_command(): the line becomes an argument list (wasmos/args.h:
   quotes and escapes honoured); its first argument is the command
2. cli_resolve_exec_path() on the command
3. Write resolved path to the xfer buffer at offset 0 (path_len bytes)
4. Write the rest of the list at offset path_len+1 (args_len bytes)
5. Send PROC_IPC_SPAWN_PATH(arg0=flags (0),
   arg1=(buffer_id << 12) | path_len, arg2=args_len)
6. Wait for PROC_IPC_RESP → get spawned pid (arg0) + spawn_flags (arg1)
   The caller-owned xfer buffer stays live until this matching PM reply arrives;
   PM reads it later by ownership rather than consuming it at send time.
   → if service/driver flag set: PM already waited for NOTIFY_READY
     → set $?="0", back to PROMPT
   → else: send PROC_IPC_WAIT(pid) → PENDING_WAIT
7. Wait for PROC_IPC_RESP → exit_code in arg1 → set $?=exit_code
8. Back to CLI_PHASE_PROMPT
```

The CLI blocks in `WAIT_IPC` during step 6 and again during step 7. A line
with an open quote, or one too long for the argument list, runs nothing and says
so.

#### Background Execution (`spawn`)

`spawn <cmd>` uses the same path resolution and xfer-buffer write as foreground,
but sets `PROC_SPAWN_PATH_FLAG_DETACH` in the IPC flags:

```
1. cli_split_command(), cli_resolve_exec_path()
2. Write path + argument list to the xfer buffer
3. Send PROC_IPC_SPAWN_PATH with FLAG_DETACH set → PENDING_SPAWN
4. Wait for PROC_IPC_RESP (pm confirms process started)
5. $? is not modified; back to CLI_PHASE_PROMPT
```

`spawn` does not block on process exit. The spawned process runs independently
until it terminates or crashes.

---

### App Registry

The **app registry** (`src/services/appreg`, started by sysinit after the
keyring) is the system's list of installed applications and of how far each
package is trusted. It registers the name `appreg` under the class `apps`.

A **pass** lists the search path -- `APP_PATH` (doc 24), then `/user/apps` --
and reads each package's app manifest with the workbench's scan and catalog
(`src/services/workbench/app_scan.c`, `app_catalog.c`): one entry per launcher
of each package that has launchers, with the launcher's icon, and one document
record per file extension a package opens (its manifest's `documents`). It then
asks the process manager about each package -- those with launchers and those
that only open documents -- one at a time (`PROC_IPC_APP_VERIFY`, doc 09, "Package Trust
Query"), and records the trust level and the signer's key id; a package whose
answer does not come within the stall limit is left unchecked and the pass
goes on. No result is
kept across passes or restarts: every pass verifies every package again, so a
listing never shows a trust that a key or allowlist change has made stale
beyond the next pass. A package that cannot be read is listed `invalid` and
marked unchecked.

**Naming rule** (`src/services/appreg/appreg_names.c`). A verified name is the
name of an entry, or the app name of a document record, of a package a trusted
key verified (system or publisher). An entry or document record of a package no
trusted key verified (unsigned, allowed or altered) whose name is a verified
name, ASCII case ignored, is listed under the package's file name, without
`.wap` -- or under its path when the file name is such a name too -- and marked
renamed. Such an entry's icon is withheld, and marked so, when the entry is
renamed or its icon is byte for byte a verified entry's icon: a client draws its
generic icon instead. An icon larger than `WASMOS_APPREG_ICON_MAX` (32 KiB) is
not served either (marked too large), so a client that leaves that much room
beside the strings reads every record. An unverified package therefore never passes for a
verified app in a listing or among a file's openers, whatever its manifest
claims.

The finished catalog, sorted, replaces the listing; the listing's
**generation** advances when it differs from the one before, and every watcher
is told. The first pass waits for `/user` to be mounted
(`FSMGR_IPC_MOUNT_WAIT_REQ`, doc 18), five seconds at most; when `/user` is
mounted after a pass has begun without it, one more pass runs. A pass also runs
on each `APPREG_IPC_REFRESH_REQ`, which is answered once a pass begun after it
has ended; requests arriving during a pass share the next one. A trust change
(`trust allow`, a key added or removed) starts no pass: a listing shows it after
the next refresh.

`APPREG_IPC_LIST_REQ` writes `wasmos_appreg_entry_t` records
(`wasmos_driver_abi.h`), each with its icon's bytes, into a region of a
transfer buffer the client owns, from a cursor on, and the generation into the
request; a listing read in several requests is one listing only while the
generation stays the same. `APPREG_IPC_OPENERS_REQ` takes a file name in the
same descriptor and writes a `wasmos_appreg_opener_t` per package that opens
it, editors first, each with its trust and its name under the naming rule.
Both answer `NOT_READY` until a pass has succeeded; until then a pass that
failed is run again after a pause. `APPREG_IPC_WATCH_REQ` adds the sender's
endpoint to the watchers, which get `APPREG_IPC_CHANGED` with each new
generation; a watcher whose queue is full is offered the newest one again until
it takes it, for 30 seconds at most, and one whose endpoint is gone is
dropped. Every exchange is an
intent on the registry's one event loop.

The trust in a listing is for showing packages: the kernel verifies a package
again on every start, so a stale listing never lets anything start.

**Describing a package.** `APPREG_IPC_DESCRIBE_REQ` tells of one package file
at an absolute path, listed or not -- a package on the desktop or in a
download folder as much as one in the search path
(`src/services/appreg/appreg_describe.c`). The registry reads the package
through its asset table, takes the app's `display_name` and icon, asks the
process manager about it, and holds the result to the naming rule against the
current listing; the answer is one `wasmos_appreg_entry_t` record (category
and arguments empty; the file name without `.wap` for a package without a
`display_name`). Describes run one at a time, in the order they arrived, and
wait for the first listing; a sender has one describe queued at most, and a
second fails `appreg.BUSY`. A display_name is bounded only by the asset table,
so a client sizes its answer room for the names it takes and treats an error
answer (`NO_ROOM` included) as unverified. Nothing is cached: every describe reads and
verifies the package again. A cache needs a key that follows a package's
bytes rather than its path -- the signature and the allowlist cover the
digest, so a moved package keeps its trust while one overwritten in place
does not -- and the filesystem names no file identity yet (#640).

**Installing and removing.** `APPREG_IPC_INSTALL_REQ` copies the package at an
absolute path into the install directory, `/user/apps`, under its file name;
`APPREG_IPC_REMOVE_REQ` unlinks a package file there. Each carries a
`wasmos_appreg_package_t` descriptor and its path in a transfer buffer the
client owns, and needs `apps.install` (doc 10), checked on the sender when the
request arrives. They run one at a time, in the order they arrived
(`src/services/appreg/appreg_install.c`):

- An install creates `/user/apps` when it is missing, copies the package to
  `<name>.part`, closes it, asks the process manager about the copy, and
  renames it over `<name>`. The copy is what is verified, so the source
  changing after it was read changes nothing installed. A copy no trusted key
  verifies whose digest is not allowed is refused (`appreg.ALTERED`): the
  kernel would refuse to start it, and the refusal is a convenience, not the
  check that matters. A failed install closes what it opened and unlinks the
  `.part` file; a crash mid-copy leaves at most a `.part` file, which no pass
  lists.
- A remove of a file that is not there fails `appreg.NOT_INSTALLED`.

A change that succeeds is answered like a refresh, by the first pass that
begins after it, with the generation of a listing that holds it (and, for an
install, the copy's trust level). Nothing is kept beside the files: the next
start lists `/user/apps` as it finds it.

**`pkg`** (`src/utils/pkg`) is the registry's client: `pkg list` prints one
line per entry, `<trust>\t<category>\t<name>\t<path>`, each note after a
tab: `renamed`, `unchecked`, `icon` (the icon is served), `withheld` or
`toolarge`;
`pkg openers <file>` prints one line per app that opens the file,
`<role>\t<trust>\t<name>\t<path>` and the notes; `pkg describe <absolute
path>` prints one line as `pkg list` does, for any package file; `pkg refresh`
has the
registry run a pass and prints the generation it ended with; `pkg watch` waits
for the listing to change, five minutes at most. `pkg install <absolute path>` and
`pkg remove <file>` (`name.wap`, `name`, or its path in `/user/apps`) make the
two changes; `pkg` declares `apps.install`, which follows the requester, so it
holds it when the console shell starts it.

The **workbench** (doc 20, "Workbench") watches the registry and takes its
LIST as the Applications menu, marking an entry no trusted key verified with a
padlock badge and saying so in its start question; it opens a document on the
desktop with the first app OPENERS names, and has the registry DESCRIBE each
package on the desktop to badge it the same way. The **explorer** asks OPENERS for a
file it opens and for its "Open with" menu, and hands the chosen package to
the workbench to start; it has the registry DESCRIBE each package row of the
folder it shows, one at a time, and marks one no trusted key verified with the
padlock and the Kind "Package (unverified)" (the crossed-out padlock and
"Package (altered)" for a package whose signature does not match its
bytes), under the name and with the icon the naming rule leaves it. A row
the registry answers with an error is unverified, under its file name and
with its kind's icon.

### Keyboard Input and VT Integration

#### Input Sources

All input arrives through the VT — there is no serial fallback. The READ step
is push-driven:

1. The CLI drains the VT queue with `cli_vt_read_char` (`VT_IPC_READ_REQ` on its
   registered TTY), one character per loop iteration until the queue is empty.
   It reads whether or not its slot is visible: the vt queues serial bytes on the
   serial-bound slot and keys on the visible one, so no gate is needed.
2. If a transient VT read error occurs (`rc < 0`) it is treated as "no char" and
   retried on the next wake (the endpoints are not torn down, and no serial
   `wasmos_console_read()` fallback is used). The exception is a read the vt
   refuses with `vt.BAD_TTY_ID`: the home slot no longer exists, which happens
   only when its pseudo slot is closed (doc 19, "Pseudo Slots"), and the CLI
   exits.
3. When nothing is queued, the CLI blocks in `cli_idle_wait`
   (`wasmos_ipc_select_wait_timeout`) until the VT pushes `VT_IPC_INPUT_NOTIFY`
   (or the backstop interval elapses) — no yield-spin.

#### Keyboard Handling

| Input          | Action                                       |
|----------------|----------------------------------------------|
| `\r` or `\n`   | Submit line; store to history; dispatch      |
| `\b` or 0x7F   | Backspace: erase last character              |
| ESC `[` `A`    | Up arrow: navigate history older             |
| ESC `[` `B`    | Down arrow: navigate history newer           |
| Any other char | Append to `g_line`, echo to console          |

Escape sequences are parsed by a 3-state machine (`g_esc_state` 0/1/2): raw
byte (0) → saw ESC (1) → saw `[` (2) → consume final letter and reset to 0.
The CLI sets its slot to `VT_INPUT_MODE_RAW`, so it does the echo and line editing
itself, for keyboard and serial input alike.

History navigation saves the current in-progress line to a scratch buffer on
the first up-arrow press and restores it on return-to-present (down to index 0).
Duplicate consecutive entries are suppressed.

#### Console Output

`console_write(s)` has one path: libc `putsn`, which calls
`wasmos_console_write`. The kernel publishes the bytes to the console ring under
the shell's controlling slot, and the vt renders them on that slot and, while the
slot is serial-bound, sends them to COM1 (doc 19, "Output Sinks"). The shell
prints whether or not its slot is visible. It sends no `VT_IPC_WRITE_REQ`, and a
program it starts inherits the slot and writes the same way.

The prompt is assembled in an 80-byte buffer (`"<cwd> wamos> "`, the directory cut
to 71 characters) and emitted as a single `console_write`, so that no other output
lands inside it.

#### On a Pseudo Slot

A shell needs nothing special to run in a terminal window: the graphical
terminal opens a vt pseudo slot and spawns `cli.wap` pinned to it
(`PROC_IPC_SPAWN_WATCHED`, doc 19 "Pseudo Slots"). The CLI reads, writes and
registers on that slot exactly as on a fixed console, and the vt's line
discipline and echo serve it unchanged. Two things differ:

- **`exit`** ends the shell (`wasmos_proc_exit(0)`) only on a pseudo slot; the
  master hears the exit and closes the slot and its window. On a fixed console
  (`g_home_tty < VT_CONSOLE_FIXED_SLOTS`) it is refused with "exit: this
  console has no other shell; use halt or reboot", because the vt starts a
  fixed slot's shell once and the console would be left without one.
- **Hangup.** When the master closes the slot (or ends), the CLI's next
  `VT_IPC_READ_REQ` fails with `vt.BAD_TTY_ID` and the CLI exits (see "Input
  Sources"). Processes it started keep running; their output is dropped.

When the vt itself ends, its `WASMOS_IPC_HANGUP` makes any shell exit with
`WASMOS_PEER_GONE`; the supervisor restarts `cli@tty1`, which awaits the vt's
successor.

---

### VT Registration

At the end of `CLI_PHASE_AWAIT_PEERS`, the CLI sends `VT_IPC_REGISTER_WRITER` with
its `g_home_tty` number and then `VT_IPC_SET_MODE_REQ` with `VT_INPUT_MODE_RAW`.
The registration makes the CLI the slot's writer, which the vt requires for the
mode request and uses to know that the slot has a shell. It carries no output.

The `vt` name can still point at a dead vt's endpoint; the registration then fails
with `WASMOS_NOENT`, and the CLI waits for the successor's binding
(`wasmos_sys_svc_watch_forget`). When the registration or the mode request fails
otherwise, the CLI continues without the vt: it prints, but receives no input.

---

### IPC Endpoints Used

The CLI connects to these services during bring-up:

| Endpoint name | Stored in          | Used for                              |
|---------------|--------------------|---------------------------------------|
| — (spawn-info) | `g_proc_endpoint` | Spawn, wait, ready, svc lookup and watches |
| `fs.vfs`      | `g_fs_endpoint`    | List, read link, chdir                |
| `vt`          | `g_vt_endpoint`    | Read, switch TTY, bind serial, register, input mode |
| `devmgr.query` | `g_devmgr_endpoint` | Resolved only; no command uses it   |

The CLI also allocates its own reply endpoint (`g_reply_endpoint`) for
receiving responses, and a VT client endpoint (`g_vt_client_endpoint`) for
VT interactions and pushes, drained by one libsys event loop (`g_loop`).

---

### Structural Invariants

1. **One outstanding request at a time.** The CLI tracks at most one
   `g_pending_req` ID. This keeps the state machine simple and makes
   test sequences deterministic.

2. **Stale response = fatal.** If `resp_req != g_pending_req` on a response in
   `WAIT_IPC`, the CLI calls `cli_fail_and_stall()`.

3. **Output goes to the controlling slot.** The shell and the programs it starts
   write only through the kernel console call; whether the text reaches the
   screen, serial, or both is decided by the vt's two selectors, never by the CLI.

4. **The line is split once.** `cli_split_command` makes `g_line` an argument
   list in a separate buffer; the command is its first argument and the rest
   is what the process receives, so nothing re-splits text later.

5. **Script scope is explicit.** `source`/`.` propagates mutations back;
   `script` does not. This is enforced by the `source_mode` parameter to
   `cli_run_script()` and the `cli_scope_from_script()` call that only
   executes in source mode.
