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
| Capabilities | `system.control` (`halt`, `reboot`); `svc.control`, `keyring.admin`, `apps.install`, `fs.inspect` and `keymap.set`, held so that `svc`, `trust`, `pkg`, `lsof` and `keymap` start from the shell (doc 10, "Signed Packages") |
| `wants_tty`  | `true` (PM allocates a controlling TTY) |
| `[deps]`     | needs `fs.vfs`; wants `vt`, `devmgr.query` |
| Memory       | `stack_pages` 16, `heap_pages` 16; `[link]` `stack_size` 8192, `initial_memory` = `max_memory` = 131072 |

The `initialize` entry takes no arguments: the entry-argument mechanism is
retired, nothing in the container carries one, and the declared signature is
empty because the process manager calls every entry with an argument count of
zero.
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
| `CLI_REQ_SEND_RETRIES` | 8192  | Times a request is sent again, a yield apart, while the peer's queue is full |
| `CLI_VT_REPLY_MS` (`cli.c`)    | 30000 | How long a vt request waits for its reply, ms |
| `CLI_WAIT_SVC_MS` (`cli.c`)    | 5000  | How long a script's `wait-svc` waits for the name, ms |
| `CLI_IDLE_WAIT_MS` (`cli.c`)   | 1000  | Longest park of the loop once the shell is up, ms; the input backstop |
| `CLI_PEER_AWAIT_MS` (`cli.c`)  | 30000 | How long bring-up waits for each peer, ms |
| `CLI_PEER_WAIT_MS` (`cli.c`)   | 100   | Park bound while a service name is awaited, ms |
| `CLI_ARG_LIST_MAX` (`cli.c`)   | 352   | A command line as an argument list, bytes |
| `CLI_LS_POOL_BYTES`, `CLI_LS_MAX_ENTRIES` (`cli.c`) | 4096, 192 | Largest listing `ls` sorts |

The line buffer is a fixed 128-byte array (`g_line[128]`); a line that reaches
127 characters is discarded. The working directory is held twice, each
`CLI_PATH_MAX` bytes and initialized to `"/"`: `g_cwd` as the user walked it,
symbolic links unresolved, and `g_cwd_phys` as fs-manager resolved it. A resolved
program path holds at most 95 characters.

---

### Phase State Machine

The shell has one endpoint (`g_endpoint`) and one libsys event loop on it
(`g_loop`, doc 09 "libsys Event Loop"). Every request it makes — to the vt,
fs-manager and the process manager — is an intent on that loop, and the reply
runs a callback. It makes no synchronous request/reply: no step waits for one
peer's answer, so while a reply or a foreground child is outstanding the loop
still dispatches the vt's pushes and hangup, child lifecycle events and
liveness probes.

Each pass of the main loop runs the step of the current `cli_phase_t` and, when
the phase did not change, polls the loop (`wasmos_sys_event_loop_poll`, which
parks until a message arrives or `poll_timeout_ms` passes) and then runs
`cli_tick`, the shell's clock:

```
CLI_PHASE_INIT
  │  set default env, create the endpoint and its loop, send
  │  PROC_IPC_NOTIFY_READY, start awaiting fs.vfs, devmgr.query and vt by name
  ▼
CLI_PHASE_AWAIT_PEERS
  │  until each peer registered or CLI_PEER_AWAIT_MS passed
  │  then: send VT_IPC_REGISTER_WRITER (without a vt: banner, PROMPT)
  ▼
CLI_PHASE_VT_SETUP
  │  no step: the registration's reply sends VT_IPC_SET_MODE_REQ, and that
  │  one's reply prints the banner
  ▼
CLI_PHASE_PROMPT
  │  emit "<cwd> wamos> " prompt
  ▼
CLI_PHASE_READ
  │  send VT_IPC_READ_REQ when a read is due; its reply delivers a character
  │  on \r/\n: cli_handle_line() returns the next phase
  │    → PROMPT (the command ended there)
  │    → WAIT_IPC (a reply or a child is outstanding)
  │    → SCRIPT (`script` / `source`)
  ▼
CLI_PHASE_WAIT_IPC
  │  no step: the reply callback or child event of the command in flight
  │  returns to PROMPT (cli_command_done)
CLI_PHASE_SCRIPT
  │  one line of the script per step; a line that waits (start, spawn, exec,
  │  wait-svc) leaves the step idle until its reply or event completes it
  ▼
CLI_PHASE_FAILED — stall loop, no recovery
```

A peer that does not register in time stays unresolved (-1): commands that need
it fail. READY is sent before any peer is awaited, because the spawner waiting
for it may be what starts that peer.

`cli_tick` gives up a vt request whose reply did not come within
`CLI_VT_REPLY_MS` (its intent is cancelled; a late reply is then reported as
unclaimed), expires name awaits past their deadline, and marks a read due every
`CLI_IDLE_WAIT_MS` while the shell reads.

One command is in flight at a time. A filesystem command is tracked by the
`PENDING_*` enum, and `cli_on_fs_reply` continues it:

| Pending state      | Triggered by                   | Resolution                         |
|--------------------|--------------------------------|------------------------------------|
| `PENDING_NONE`     | —                              | —                                  |
| `PENDING_LIST`     | `ls`                           | listing chunks → print entries     |
| `PENDING_CD`       | `cd`                           | FS_IPC_RESP → update `g_cwd`, `g_cwd_phys` |
| `PENDING_LS_LINK`  | a symbolic link while `ls` prints | FS_IPC_RESP → print its target, go on printing |

A spawn in flight is tracked by `g_spawn` ("Process Execution"), a vt request
by `g_vt_req`.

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
| `PATH` | `/wasmos/apps:/wasmos/system/services:/wasmos/system/drivers:/wasmos/system/utils`, then `/examples/hello:/examples/apps:/examples/probes` where the examples volume is built | yes      |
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
- Set to `"0"` when a service or driver started in the foreground reports
  READY (`PROC_IPC_CHILD_READY`), and to its exit status when it ends before
  that.
- Set to the decimal exit status when a foreground application exits
  (`PROC_IPC_CHILD_EXITED`).
- Not modified by a command that could not be resolved, by a spawn that failed
  (which prints `exec failed: <reason>`), or by `spawn` (detached background
  invocations).

In a script, `${?}` after `exec` is the child's exit status, or the packed code
(`abi/errors.yaml`) the exec failed with: `fs.NOT_FOUND` for a command that
does not exist, the process manager's refusal otherwise.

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
`system/utils/<name>.wap` and run by name, since `/wasmos/system/utils` is on the
default `PATH`. The behavior of some is documented below.

#### `ps` Output Format (standalone `ps` tool)

```
processes: <count> (run <n>, ready <n>, blk <n>, zmb <n>)
sched: ticks <n>
 pid ppid state runtime  ring thr/live  cpu linmem(bytes) kstack(bytes) kmem(bytes)  mem(bytes) cpu(ticks) name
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

`ring` is the privilege ring the process's code runs in, the value of
`/sys/proc/<pid>/ring` ([Sysfs](40-sysfs.md)): `3` once any thread of the
process has been set up to run in user mode (CPL 3 / EL0) -- a ring-3 native
image, a WARP process from its first guest call on, so a freshly spawned WARP
process can briefly read `0` -- and `0` for code that only runs in the kernel
(a ring-0 native image, the kernel's own processes).

The `ps tree` view prints a DFS-ordered hierarchy with 2-space indentation per
depth level, one `<name> (pid <n>, runtime=<tag>, ring=<0|3>, cpu=<n>)` line a
process; maximum depth is 16.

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
    uint32_t ring;
} wasmos_proc_stats_t;
```

`ring` occupies the four bytes after `last_cpu` that pad the record to its
8-byte alignment, so the record stays 80 bytes and a binary that declares it
without `ring` reads the same size.

`runtime_tag` is an 8-byte, NUL-padded subsystem label. Package-backed processes
report the resolved subsystem runtime (`WARP` or `NATIVE`), a process a broker
realises reports the broker's registered subsystem (`WSCRIPT`), and internal
kernel-managed processes use `KERNEL`. The execution environment behind a
brokered process is not in the record; `/sys/proc/<pid>/host` reports it
([sysfs](40-sysfs.md)).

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

`tty <0-3>` sends `VT_IPC_SWITCH_TTY` with the target TTY number; the vt's
reply ends the command. Switching to TTY 0 prints
`"switched to tty0 (system console)"`.

`tty -s <1-3>` sends `VT_IPC_BIND_SERIAL_REQ`: the serial console moves to that
slot and the visible slot does not change (doc 19). The vt refuses slot 0.

A refusal prints the vt's packed code; a request with no reply within
`CLI_VT_REPLY_MS` prints `libsys.NO_REPLY`'s.

#### Scripting

| Command            | Scope semantics                                          |
|--------------------|----------------------------------------------------------|
| `script <file>`    | Child snapshot: only exported vars are cloned into the   |
|                    | script's scope; mutations do not propagate back          |
| `source <file>`    | Current scope: locals + exports cloned; mutations        |
| `. <file>`         | written back to CLI env after the script exits           |

Both modes run on the resumable script runner (`wasmos_script_runner_*`,
`wasmos/script.h`), stepped one line per pass of the main loop in
`CLI_PHASE_SCRIPT`. A command that waits returns `WASMOS_SCRIPT_HOOK_PENDING`
and is finished by `wasmos_script_runner_complete()` from the loop callback its
reply or event runs, so the shell waits for nothing inside a hook:

| Callback      | Maps to                                            | Continues at |
|---------------|----------------------------------------------------|--------------|
| `on_start`    | watched spawn (`cli_spawn_line`, `CLI_SPAWN_START`) | a service's or driver's READY (or its exit); the spawn reply for an app |
| `on_spawn`    | watched spawn (`CLI_SPAWN_START`)                  | as `on_start` |
| `on_exec`     | watched spawn (`CLI_SPAWN_WAIT_EXIT`)              | the child's exit, whose status is `${?}`; a service's or driver's READY does not end it |
| `on_wait_svc` | `wasmos_sys_svc_watch_start`                       | the name's binding, or `CLI_WAIT_SVC_MS` |
| `on_echo`     | `console_write` + newline                          | — |
| `on_echo_ex`  | `console_write` + optional newline                 | — |
| `on_export`   | no-op (exports handled by script state)            | — |
| `on_load`     | filesystem job (`cli_file_open`, then a first read) | the file's first text (`wasmos_script_runner_feed`) |
| `on_read`     | the next read of the file's job (`cli_file_read`)  | the next piece of text, or the end of the file |
| `on_unload`   | the job's close (`cli_file_close`)                 | — (a read still waiting is overtaken by the close) |

A script's `exec` differs from a line typed at the prompt: typed, a service or
driver returns the prompt at its READY with `$? = 0`; in a script, `exec` waits
for the exit of whatever it started. Whether a child owes a READY is read from
its package flags in the spawn reply (service or driver), which is the process
manager's rule for the built-in subsystems; the reply does not carry the
subsystem's own verdict (`TODO` at `cli_on_spawn_reply`).

A `start`, `spawn` or `wait-svc` that fails does not fail the script. A script
that ends prints `script ok` / `source ok`; one that cannot be opened or fails
prints nothing.

The shell reads every script file itself (the runner's `on_load`, `on_read`
and `on_unload` hooks): one filesystem job per open file
(`src/services/cli/cli_file.c`) opens it, reads it a chunk at a time and closes
it through the libsys fs layer on the shell's loop, whose fs channel carries
its requests (`wasmos_sys_wasm_fs_*_async`, doc 32 §51), and feeds each chunk to the runner
as it arrives (`wasmos_script_runner_feed()`). The runner asks for the next
chunk only when it holds no whole line of the file, and runs a line as soon as
it is whole -- at its newline, at `WASMOS_SCRIPT_LINE_MAX - 1` bytes, or at the
end of the file -- so a nested file is read only while it runs and a file that
never ends runs line by line: `source /dev/tty` runs each line as it is typed,
until the terminal hangs up (end of file) or a line fails the script. A file
that cannot be opened or read fails the script. The shell keeps serving its
loop while a read waits, and makes no libc file call: no step and no command
waits for fs-manager outside the loop.

Each job, and each filesystem command (`cd`, `ls`), resolves fs-manager's
endpoint when it starts (`cli_file_fs_endpoint`), so a restarted fs-manager is
reached at its new endpoint, and makes the shell's endpoint await it, so its
end (`WASMOS_IPC_HANGUP`) rejects the job's request with `WASMOS_PEER_GONE`.
A job started after fs-manager ended fails with `WASMOS_PEER_GONE` at once.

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

The CLI resolves executable paths through `cli_resolve_exec_path()`, and a bare
name through the command lookup (`cli_lookup_start`):

1. Take the first argument of the line's argument list (`cli_split_command`)
   as the program name.
2. Convert any backslash to forward-slash in the extracted name.
3. Append `.wap` if the name does not already end with `.wap`.
4. If the name is an absolute path (`/`-prefixed), use it directly.
5. If the name contains no `/`, search `PATH` directories in order:
   - Split `PATH` on `:`.
   - For each segment, probe `<segment>/<name>` by opening it (and closing it
     again) as a filesystem job on the shell's loop. First success wins.
   - If `PATH` exhausted, try `<cwd>/<name>`.
   - A probe that finds the candidate absent (`fs.NOT_FOUND`, `fs.NOT_DIR`,
     `fs.IS_DIR`) moves on to the next candidate. Any other failure ends the
     lookup -- a later directory's same-named program is not the one the
     failed directory may hold -- and prints `could not look up <cmd>:
     <domain>/<code>`; when every probe found its candidate absent the shell
     prints `no such command found: <cmd>`. In a script the command's `${?}`
     is that failure, or `fs.NOT_FOUND`. The probes are requests on the
     shell loop's fs channel, so a full fs-manager queue refuses none of
     them.
   The probes run from the main loop between polls, so the shell serves its
   loop while fs-manager answers them.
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
3. cli_spawn_send(): acquire a transfer buffer and write a
   wasmos_spawn_watch_desc_t at offset 0 (notify_endpoint = the shell's
   endpoint, tty = 0), the resolved path behind it and the rest of the list
   behind the path; lend the buffer to the process manager READ|WRITE
4. Send PROC_IPC_SPAWN_WATCHED(arg0=buffer_id, arg1=0, arg2=region size) as an
   intent; the shell is in WAIT_IPC
5. Reply (cli_on_spawn_reply): release the buffer
   → PROC_IPC_ERROR: print "exec failed: <reason>", back to PROMPT
   → PROC_IPC_RESP: pid in arg0, app flags in arg1
6. Event on the shell's endpoint for that pid:
   → app: PROC_IPC_CHILD_EXITED → $? = exit status (arg1)
   → service/driver: PROC_IPC_CHILD_READY → $? = "0";
     PROC_IPC_CHILD_EXITED first → $? = exit status
7. Back to CLI_PHASE_PROMPT
```

Every spawn the shell makes is a watched spawn (doc 09, "Watched Spawn"): the
request is a descriptor in a buffer the shell owns, the process manager reaps
the child, and the child's READY and exit arrive as events behind the spawn's
reply. The shell sends neither `PROC_IPC_SPAWN_PATH` nor `PROC_IPC_WAIT`. The
prompt returns only after step 6; until then the shell reads no input, and the
loop keeps dispatching. A path longer than `SPAWN_WATCH_PATH_MAX` or an
argument list longer than `SPAWN_WATCH_ARGS_MAX` is refused before anything is
sent (`fs.PATH_TOO_LONG`, `proc_spawn.ARGS_TOOBIG`). A line with an open quote,
or one too long for the argument list, runs nothing and says so.

#### Background Execution (`spawn`)

`spawn <cmd>` sends the same watched spawn and ends at the process manager's
reply (step 5): `$?` is not modified, a failure prints
`spawn failed: <reason>`, and the child's events are dropped when they arrive.
The spawned process runs independently until it terminates or crashes.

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

**The app catalog.** The passes before the first refresh take the packages the
build installed from the build's app catalog, `/wasmos/system/apps.catalog`
(doc 13, "Signed Files"), instead of reading and verifying each. The registry
reads it once, at start, through `PROC_IPC_SIGNED_FILE_READ` (doc 09, "Signed
File Read") while the first pass waits for `/user`, and uses it only when the
process manager reports it signed by the system key and it parses
(`appreg_catalog.c`); otherwise it logs one line naming why and every pass
reads every package. A pass lists each directory of the search path as
before; a package the catalog describes, by its absolute path, is cataloged
from the catalog's prefix with the catalog's trust and key id
(`app_scan_set_lookup`), neither opened nor verified -- except one the catalog
calls `invalid`, which is verified as above, so an allowlist entry or a key
added since the build shows as on a full pass. A package the catalog does not
describe -- one added since the build, those in `/user/apps` -- is read and
verified; one it describes that is not on disk is not listed. Such a listing
says what the build installed, not what is on disk now: a package replaced
since shows the catalog's trust until the first `APPREG_IPC_REFRESH_REQ`,
which drops the catalog, so that pass and every later one read and verify
every package. A launch of a package shown as verified is checked when it
starts (`SPAWN_WATCH_FLAG_VERIFIED`, doc 09, "Watched Spawn").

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
(`FSMGR_IPC_MOUNT_WAIT_REQ`, doc 18), five seconds at most. `/examples`, in a
configuration that builds the examples volume, is waited for too but holds no
pass back, because a machine without `examples.img` never mounts it. When
either is mounted after a pass has begun without it, one more pass runs. A pass also runs
on each `APPREG_IPC_REFRESH_REQ`, which is answered once a pass begun after it
has ended; requests arriving during a pass share the next one. A pass takes as
long as there are packages to read and verify, so while it moves on, every
REFRESH, INSTALL and REMOVE waiting for it -- those it answers and those
queued for the next pass behind it -- gets `APPREG_IPC_PROGRESS` with its own
request id and the running pass's step count (filesystem answers to its scan,
then packages verified; it starts over with each pass) at most once a second
(`appreg_waiters.c`); a full queue drops one, and the next carries the newer
count. A trust change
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
again on every start, so a stale listing never lets anything start, and a
start that carries the listing's promise (`SPAWN_WATCH_FLAG_VERIFIED`) is
refused when the package no longer keeps it.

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
registry run a pass and prints the generation it ended with, waiting as long
as the registry reports progress and giving up after 30 s without any; `pkg watch` waits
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

1. The CLI sends `VT_IPC_READ_REQ` for its registered TTY as an intent whenever
   a read is due: on entering the READ phase, after a reply that carried a
   character (so the queue is drained until it answers empty), on the VT's
   `VT_IPC_INPUT_NOTIFY`, and at the `CLI_IDLE_WAIT_MS` backstop. One read is in
   flight at a time. It reads whether or not its slot is visible: the vt queues
   serial bytes on the serial-bound slot and keys on the visible one, so no
   gate is needed.
2. A read the vt refuses, or one that cannot be sent, is retried at the next
   notify or backstop (no serial `wasmos_console_read()` fallback is used). The
   exception is a read the vt refuses with `vt.BAD_TTY_ID`: the home slot no
   longer exists, which happens only when its pseudo slot is closed (doc 19,
   "Pseudo Slots"), and the CLI exits.
3. When nothing is due, the CLI is parked in the loop's poll until a message
   arrives or `CLI_IDLE_WAIT_MS` elapses — no yield-spin.
4. No read is sent while a command, a foreground child or a script is in
   flight; what is typed meanwhile stays in the vt's queue for the next prompt.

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
its `g_home_tty` number, and from that reply's callback `VT_IPC_SET_MODE_REQ` with
`VT_INPUT_MODE_RAW` (`CLI_PHASE_VT_SETUP`); the banner and the first prompt
follow the second reply, so the order of the two requests is the order of
their replies.
The registration makes the CLI the slot's writer, which the vt requires for the
mode request and uses to know that the slot has a shell. It carries no output.

The `vt` name can still point at a dead vt's endpoint; the registration then fails
with `WASMOS_NOENT`, and the CLI waits for the successor's binding
(`wasmos_sys_svc_watch_forget`). When the registration or the mode request is
refused, cannot be sent, or has no reply within `CLI_VT_REPLY_MS`, the CLI logs
the code and continues without the vt: it prints, but receives no input.

---

### IPC Endpoints Used

The CLI connects to these services during bring-up:

| Endpoint name | Stored in          | Used for                              |
|---------------|--------------------|---------------------------------------|
| — (spawn-info) | `g_proc_endpoint` | Watched spawn, ready, svc watches |
| `fs.vfs`      | `g_fs_endpoint`    | List, read link, chdir                |
| `vt`          | `g_vt_endpoint`    | Read, switch TTY, bind serial, register, input mode |
| `devmgr.query` | `g_devmgr_endpoint` | Resolved only; no command uses it   |

The CLI creates one endpoint of its own (`g_endpoint`): every request is sent
from it, and every reply, vt push, service-name event and child lifecycle event
arrives on it and is dispatched by the one libsys event loop (`g_loop`).

---

### Structural Invariants

1. **One command in flight at a time.** The shell reads no input while a
   command's reply, a foreground child or a script is outstanding. This keeps
   the state machine simple and makes test sequences deterministic.

2. **No synchronous request/reply.** Every request is an intent on `g_loop`;
   nothing but the loop receives from `g_endpoint`. A message that matches no
   intent and no handler is reported (`[cli] unclaimed ipc ...`), not fatal.

3. **Output goes to the controlling slot.** The shell and the programs it starts
   write only through the kernel console call; whether the text reaches the
   screen, serial, or both is decided by the vt's two selectors, never by the CLI.

4. **The line is split once.** `cli_split_command` makes `g_line` an argument
   list in a separate buffer; the command is its first argument and the rest
   is what the process receives, so nothing re-splits text later.

5. **Script scope is explicit.** `source`/`.` propagates mutations back;
   `script` does not. This is enforced by the `source_mode` parameter to
   `cli_script_start()` and the `cli_scope_from_script()` call that only
   executes when a sourced script ends without failing.
