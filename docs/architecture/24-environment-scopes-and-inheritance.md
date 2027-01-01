## Environment Scopes and Inheritance

> **Documentation status: Implemented reference.** One diagnostic is deferred:
> an `if` left open at end of file is not reported (Structural Invariants, 6).

This document describes the implemented environment model: the CLI variable
store, the script engine state object, scope creation and propagation rules,
the kernel kenv store, and how each execution context handles variable lookup,
mutation, and inheritance.

---

### Three Distinct Env Layers

The system has three separate, loosely coupled env layers:

| Layer                        | Owner               | Storage                           | Scope                      |
|------------------------------|---------------------|-----------------------------------|----------------------------|
| CLI variable list (`g_env`)  | `cli.c`             | heap-allocated singly-linked list | CLI session only           |
| Script state tables          | `libc/src/script.c` | `wasmos_script_state_t`           | per script run             |
| Kernel kenv store (`g_kenv`) | `src/kernel/kenv.c` | flat static array                 | global: kernel and guests  |

These layers are bridged explicitly at CLI–script transitions and when
sysinit runs `export` commands. They are not automatically synchronized.

---

### CLI Variable List

Defined in `src/services/cli/cli_types.h` and implemented in
`src/services/cli/cli.c`.

#### `cli_env_var_t`

```c
typedef struct cli_env_var {
    char name[CLI_ENV_NAME_MAX];   // 24
    char value[CLI_ENV_VALUE_MAX]; // 96
    uint8_t is_export;             // 0 = local, 1 = exported
    struct cli_env_var *next;
} cli_env_var_t;
```

Limits: `CLI_ENV_NAME_MAX = 24`, `CLI_ENV_VALUE_MAX = 96`.

The entire CLI env is stored as a single singly-linked list `g_env`. There
are no separate local/export containers; the `is_export` flag distinguishes
the two kinds. New entries are prepended (LIFO order within a kind).

#### Lookup

`cli_env_get(name)` searches the list in two passes:
1. First scan for `is_export == 0` (local) matching `name`.
2. Then scan for `is_export == 1` (exported) matching `name`.

This gives locals priority over exports when both have the same name.

#### Mutation

`cli_env_set(name, value, is_export)`:
- If `value` is NULL or empty: find and remove the matching entry.
- If the entry exists (same name + same is_export): update `value` in-place.
- If not found: prepend a new node.
- Rejects names ≥ 24 characters; rejects values ≥ 96 characters.

CLI commands:

| Command            | Effect                                   |
|--------------------|------------------------------------------|
| `set VAR=value`    | `cli_env_set(name, value, 0)` — local    |
| `export VAR=value` | `cli_env_set(name, value, 1)` — exported |
| `set VAR=`         | removes local entry                      |
| `export VAR=`      | removes exported entry                   |

A name can appear independently in both local and exported lists. `cli_env_get`
returns the local value first.

#### Default Environment

`cli_env_init_defaults()` runs at CLI startup:

```c
cli_env_set("PATH", CLI_DEFAULT_PATH, 1);
cli_env_set("?", "0", 0);
```

`CLI_DEFAULT_PATH` is `/wasmos/apps:/wasmos/system/services:/wasmos/system/drivers:/wasmos/system/utils`,
followed by `/examples/hello:/examples/apps:/examples/probes` in a
configuration that builds the examples volume (`WASMOS_EXAMPLES_VOLUME`,
doc 42, Decision 11).

`PATH` is exported; `?` (last exit code) is local. The CLI also exports `PWD`
whenever the working directory changes, and removes it when the path does not fit
a value.

#### PATH Resolution

`cli_resolve_path_from_pathvar(prog, resolved, resolved_len, out_reason)`:
- Reads `PATH` via `cli_env_get("PATH")`.
- Iterates colon-separated segments, builds `<segment>/<prog>` (max 96-char candidate).
- Probes each with `open(candidate, O_RDONLY)`.
- Returns 0 with the first match in `resolved`, or -1 with `*out_reason` set: 0
  when every candidate is absent, else the first packed error that was not
  `WASMOS_ERR_FS_NOT_FOUND`.

Used when a command name contains no `/`. When `PATH` has no match,
`cli_resolve_exec_path` tries the working directory.

---

### Script Engine State

Defined in `src/libc/include/wasmos/script.h`.

#### `wasmos_script_state_t`

```c
typedef struct {
    wasmos_script_env_node_t *locals;          // local variable table
    wasmos_script_env_node_t *exports;         // exported variable table
    int32_t                   last_exit_code;  // set by exec; read as ${?}
    int32_t                   exec_depth;      // open `if` blocks whose branch is taken
    int32_t                   total_depth;     // open `if` blocks, taken or skipped
    uint8_t                   seen_else[WASMOS_SCRIPT_IF_DEPTH]; // 64
} wasmos_script_state_t;
```

#### `wasmos_script_env_node_t`

```c
typedef struct wasmos_script_env_node {
    wasmos_script_env_pair_t pair;              // name[33], value[256]
    struct wasmos_script_env_node *next;
} wasmos_script_env_node_t;
```

Limits: `WASMOS_SCRIPT_ENV_NAME_MAX = 33`, `WASMOS_SCRIPT_ENV_VAL_MAX = 256`
(the CLI's `CLI_ENV_VALUE_MAX`),
`WASMOS_SCRIPT_LINE_MAX = 256`, `WASMOS_SCRIPT_IF_DEPTH = 64`.

Unlike the CLI list, the script engine maintains `locals` and `exports` as
two separate linked lists.

#### Variable Lookup in Script Context

`script_scope_get(state, name)`:
1. Search `state->locals`.
2. If not found, search `state->exports`.

`${}` expansion calls `script_scope_get` for all variable names other
than `?`, which is formatted from `state->last_exit_code`.

#### Child Scope Creation

`wasmos_script_state_init_child(child, parent)`:
- Clears child to zero.
- Sets `child->last_exit_code = parent->last_exit_code`.
- Deep-clones `parent->exports` into `child->exports` (order preserved).
- `child->locals` starts empty.
- After creation, parent and child scopes are fully independent.

The clone fails gracefully: if `malloc` fails mid-clone, the partially
built export list is disposed and `child->exports` is left null.

#### State Lifecycle

- `wasmos_script_state_init(state)` — `memset` to zero.
- `wasmos_script_state_dispose(state)` — frees locals and exports lists;
  resets exec_depth and total_depth to 0.

---

### Script Commands and Scope Semantics

A `wasmos_script_runner_t` opens the file -- or, with an `on_load` hook, has
its host read it and feed the text as it arrives (`wasmos_script_runner_feed`,
the CLI's way) -- reads lines one at a time, strips
leading/trailing whitespace, skips blank lines and `#` comments, and dispatches
each line via `script_exec_line`. `wasmos_script_runner_step` returns
`WASMOS_SCRIPT_STEP_DONE` (0), `_PENDING` (1), `_MORE` (2) or `_ERROR` (-1). A
hook that cannot finish at once returns `WASMOS_SCRIPT_HOOK_PENDING`, and the
owner resumes the script with `wasmos_script_runner_complete`, so an event-driven
service never blocks in a hook. `wasmos_script_run(state, ops, path)` is the
synchronous wrapper (`wasmos-script` uses it); it returns 0 or a packed code of
the `script` error domain.

A `script` or `source` file is a frame on the runner's stack, at most
`WASMOS_SCRIPT_NEST_MAX` (8) deep. A nested file that cannot be opened, or that
exceeds the depth, sets `last_exit_code` to -1 and fails the whole script.

Lines are only executed when `exec_depth == total_depth`
(i.e. the current conditional branch is taken). `if`/`else`/`endif` adjust
these counters without caring about the executing flag.

#### Command Reference

| Command              | Scope effect                                                                                                                         |
|----------------------|--------------------------------------------------------------------------------------------------------------------------------------|
| `set VAR=value`      | Write to `state->locals`                                                                                                             |
| `export VAR=value`   | Write to `state->exports`; call `ops->on_export`                                                                                     |
| `set VAR=`           | Delete from `state->locals`                                                                                                          |
| `export VAR=`        | Delete from `state->exports`; call `ops->on_export` with an empty value                                                              |
| `echo <text>`        | Expand `${}` and flags; call `ops->on_echo_ex`, or `ops->on_echo` when that is null                                                  |
| `start <path>`       | Call `ops->on_start` (spawn + wait for ready)                                                                                        |
| `spawn <path>`       | Call `ops->on_spawn` (fire-and-forget)                                                                                               |
| `exec <path> [args]` | Call `ops->on_exec`; store exit code in `state->last_exit_code`                                                                      |
| `wait-svc <name>`    | Call `ops->on_wait_svc`                                                                                                              |
| `service <unit> …`   | Call `ops->on_service` with the unit specification; ignored when null (the CLI provides none)                                        |
| `script <file>`      | Create child via `wasmos_script_state_init_child`; run it in a nested frame; propagate child's `last_exit_code` back to parent; dispose child |
| `source <file>`      | Run the file in a nested frame with the same state, no child                                                                         |
| `. <file>`           | Same as `source`                                                                                                                     |

All path and value arguments are subject to `${}` expansion before use. A failed
`start` fails the script; the results of `spawn`, `wait-svc` and `exec` do not.
An assignment whose name is 33 characters or longer is ignored, a value is
truncated to 128 characters, and one pair of surrounding double quotes is
stripped.

#### Conditional Execution

```
if <cond> then
    ...
else
    ...
endif
```

`total_depth` increments on `if`; decrements on `endif`. `exec_depth` tracks
which branches are active.

Conditions supported by `script_eval_condition`:

| Form         | Test                                                   |
|--------------|--------------------------------------------------------|
| `-f <path>`  | `stat` succeeds and mode is not a directory            |
| `-d <path>`  | `stat` succeeds and mode is `S_IFDIR`                  |
| `LHS == RHS` | numeric equality if both parse as int64; else `strcmp` |
| `LHS != RHS` | numeric or string inequality                           |
| `LHS < RHS`  | numeric only                                           |
| `LHS > RHS`  | numeric only                                           |
| `LHS <= RHS` | numeric only                                           |
| `LHS >= RHS` | numeric only                                           |
| `! <cond>`   | negate any of the above                                |

LHS and RHS are both subject to `${}` expansion.

An `if` left open at end of file is not reported, and its depth is not reset
(Structural Invariants, 6).

#### `echo` Expansion

`wasmos_script_echo_expand` processes flags before the text body:
- `-n` — suppress trailing newline.
- `-e` — enable escape sequences (`\n`, `\t`, `\r`, `\a`, `\b`, `\f`, `\v`).
- `-E` — disable escape sequences (default).
- `--` — end of flags.

Within the text body: `${VAR}` expands via the provided resolver; single-
quoted tokens suppress `${}` expansion and escapes; double-quoted tokens
suppress whitespace-splitting but allow `${}`.

---

### CLI–Script Bridge

The CLI keeps `g_env` as its primary env store and converts to/from
`wasmos_script_state_t` only at script/source boundaries.

#### `cli_scope_to_script(state, include_locals)`

Disposes and reinitializes `state`, then walks `g_env`:
- Copies all `is_export == 1` entries into `state->exports`.
- If `include_locals == 1`: also copies `is_export == 0` entries into
  `state->locals`.

Called with `include_locals = 0` for `script`, and `include_locals = 1`
for `source`.

#### `cli_scope_from_script(state)`

Clears `g_env`, then rebuilds it from the script state:
- All entries in `state->exports` → `cli_env_set(name, value, 1)`.
- All entries in `state->locals` → `cli_env_set(name, value, 0)`.

Called only in source mode, after the script's runner reports
`WASMOS_SCRIPT_STEP_DONE`. A script that fails leaves `g_env` as it was.

#### `cli_script_start(path, source_mode)` and `cli_script_step()`

The shell drives a runner from its main loop (`src/services/cli/cli.c`) and
reads each script file as a filesystem job whose chunks it feeds to the runner
(doc 23, "Scripts"):

```
cli_script_start(path, source_mode):
    cli_scope_to_script(&g_cli_script_state, source_mode)
    wasmos_script_runner_start(&g_runner, &g_cli_script_state, &ops, path)
        -> on_load(path): open the file as a job; its first read follows

loop turn:
    a job's read answers  -> wasmos_script_runner_feed(&g_runner, chunk, len)
                             (len 0 at the end of the file, < 0 for a failure)
    a command's reply     -> wasmos_script_runner_complete(&g_runner, rc, exit)
    cli_script_step():
        step = wasmos_script_runner_step(&g_runner)
            -> on_read() when the newest file holds no whole line
            -> on_unload() when a file ends: close its job
        PENDING: wait for the loop;  MORE: step again
        DONE:   if source_mode: cli_scope_from_script(&g_cli_script_state)
        ERROR:  g_runner.error names the failure; g_env is left as it was
```

#### `cli_script_on_export` is a no-op

In the CLI's `wasmos_script_ops_t`, `on_export` does nothing:

```c
static int cli_script_on_export(void *user, const char *name, const char *value) {
    (void)user; (void)name; (void)value;
    return 0;
}
```

`export VAR=value` in a CLI-driven script writes only to the in-memory script
state's `exports` table. It does not modify `g_env` and does not call
`wasmos_env_set`. Changes reach `g_env` only in source mode when
`cli_scope_from_script` replays the script state back into the CLI list.

---

### Scope Inheritance Rules

| Scenario               | Parent scope content transferred to child            | Child changes visible in parent       |
|------------------------|------------------------------------------------------|---------------------------------------|
| CLI `script <file>`    | exported vars only → `state.exports`; locals omitted | No (source_mode=0, no callback)       |
| CLI `source <file>`    | all vars → state (exports + locals)                  | Yes (cli_scope_from_script after run) |
| Script `script <file>` | `state.exports` deep-cloned into child               | Only `last_exit_code` propagates back |
| Script `source <file>` | same state object used by the nested frame           | All mutations persist in place        |
| CLI `spawn <cmd>`      | not transmitted (no env-passing mechanism)           | No                                    |

The CLI does not pass `g_env` to spawned processes via any IPC mechanism.
Spawned processes receive no env from their parent and read the kernel kenv
store directly if they call `wasmos_env_get`.

---

### Kernel kenv Store

Implemented in `src/kernel/kenv.c` (`src/kernel/include/kenv.h`), with the
hostcall wrappers in `src/kernel/warp/link.cpp`.
This is a flat, global, process-agnostic key-value store protected by the
spinlock `g_kenv_lock`. The kernel uses it directly through `kenv_get`,
`kenv_set`, `kenv_unset`, `kenv_count`, `kenv_reset` and `kenv_load_cmdline`.

#### `kenv_entry_t`

```c
typedef struct {
    uint8_t in_use;
    char    key[KENV_KEY_MAX];    // 33 (null-terminated)
    char    value[KENV_VAL_MAX];  // 129 (null-terminated)
} kenv_entry_t;

static kenv_entry_t g_kenv[KENV_MAX_ENTRIES];  // 64 entries
```

Constants: `KENV_MAX_ENTRIES = 64`, `KENV_KEY_MAX = 33`, `KENV_VAL_MAX = 129`.

#### Hostcalls

| Function                                               | Success                                                      |
|--------------------------------------------------------|--------------------------------------------------------------|
| `wasmos_env_get(name, name_len, buf, buf_len) → int32` | Bytes written, without the NUL it adds; truncated to `buf_len` |
| `wasmos_env_set(name, name_len, val, val_len) → int32` | 0; `val_len` 0 stores an empty string                        |
| `wasmos_env_unset(name, name_len) → int32`             | 0, whether or not the key existed                            |

Failures are packed negative codes: `WASMOS_INVAL` for a bad length,
`WASMOS_ERR_ENV_TOO_LONG` for a name or value over the limits,
`WASMOS_ERR_ENV_NOT_FOUND` from `env_get`, `WASMOS_ERR_ENV_TABLE_FULL` from
`env_set`, and `WASMOS_ERR_KERNEL_BAD_POINTER` for a buffer outside the caller's
memory. `abi/hostcalls.yaml` specifies that `env_unset` always returns 0.

The guest declarations are generated from `abi/hostcalls.yaml` into
`abi/generated/c/wasmos_imports.h`.

The WARP wrappers check pointers against the caller's linear memory.

#### kenv Semantics

The kenv table is a flat global: all WASM processes read and write the same
table. There is no per-process namespace, no scoping, and no inheritance.

The table has three writers in boot order:

1. The kernel loads `\kernel.cmdline` from the ESP (`kenv_load_cmdline`); an
   option without `=` gets the value `1`. The kernel reads its own settings, such
   as `linmem.slots`, `log.serial` and the `debug.*` switches, back from here.
2. The kernel publishes `boot.partition`, the LBA range the firmware booted from,
   as `<start>:<count>` in hexadecimal. device-manager reads it to find the
   `/boot` volume ([Volume Manager](37-volume-manager.md)).
3. Sysinit calls `wasmos_env_set` from its `on_export` handler whenever
   `export VAR=value` appears in `sysinit.rc`.

Guests read the store with `wasmos_env_get` or libc `getenv`, which returns a
pointer to one static buffer.

Published by sysinit: `APP_PATH`, the `:`-separated directories the
workbench's Applications menu searches for installed apps (doc 20,
"Workbench").

---

### Sysinit Script Engine

Sysinit (`src/services/sysinit/init.c`) drives a `wasmos_script_runner_t`
(`g_runner`) from its event loop, with a single flat `g_script_state` (no parent
state). The script
path is `SYSINIT_SCRIPT_PATH = "/wasmos/system/sysinit.rc"`.

The script is `scripts/system/sysinit.rc`; most lines hand a supervised unit to
the supervisor with `service`. An abridged excerpt:

```sh
echo "Starting system services..."

service vt /wasmos/system/services/vt.wap class=required
service keyring /wasmos/system/services/keyring.wap class=required
wait-svc keyring

exec /wasmos/system/utils/mkdir.wap -p /var/log /tmp
if -f /wasmos/system/drivers/fs_sysfs.wap then
    exec /wasmos/system/utils/ln.wap -s /sys/devices/char /dev
endif

service gfxcomp /wasmos/system/services/gfxcomp.wap class=required
wait-svc gfx

export APP_PATH=/wasmos/apps:/examples/apps:/wasmos/system/utils

if -f /wasmos/system/services/workbench.wap then
    service workbench /wasmos/system/services/workbench.wap restart=always
endif

service cli@tty1 /wasmos/system/services/cli.wap restart=always class=required tty=1
```

The sysinit `on_export` handler:
```c
static int sysinit_on_export(void *user, const char *name, const char *value) {
    /* abridged: lengths computed from name and value */
    return wasmos_env_set(name, name_len, value, val_len);
}
```

This means `export` lines in `sysinit.rc` write directly to the kernel kenv
store and are immediately visible to all WASM processes.

---

### Variable Limits Summary

| Context                             | Name max | Value max | Table size          |
|-------------------------------------|----------|-----------|---------------------|
| CLI (`cli_env_var_t`)               | 24       | 96        | Unbounded heap list |
| Script (`wasmos_script_env_node_t`) | 33       | 129       | Unbounded heap list |
| Kernel kenv                         | 33       | 129       | 64 entries fixed    |

CLI names and values are more constrained than script/kenv. A name or value
that fits in a script variable but not in a CLI variable is dropped when
`cli_scope_from_script` converts it, because `cli_env_set` refuses it.

---

### Structural Invariants

1. **`export` in a CLI-run script does not touch `g_env` directly.** The
   CLI's `on_export` is a no-op. Script exports reach `g_env` only in source
   mode via `cli_scope_from_script`, or not at all in script mode.

2. **kenv is process-global.** Any process can overwrite any kenv entry.
   There is no per-process namespace or ownership check on `env_set`.

3. **PATH is CLI-local.** The default PATH is set in `g_env` at CLI startup
   and is used only by `cli_resolve_path_from_pathvar`. It is not exported
   to spawned processes and is not stored in kenv.

4. **`?` is kept separately by the script engine and the CLI.** The script engine
   updates `state->last_exit_code` after each `exec` command. The CLI
   maintains `?` as a local `cli_env_var_t`, set after each program it runs. These are not
   automatically synchronized when crossing script boundaries.

5. **Scope independence after child creation.** After
   `wasmos_script_state_init_child`, the child's export table is a deep
   copy. Mutations to child exports do not affect the parent's exports and
   vice versa.

6. **Unclosed if blocks are silently tolerated.** `wasmos_script_runner_step`
   neither reports nor resets `total_depth > 0` at end of file. A `source`d file
   shares its state with its parent, so the open depth carries over into the
   lines that follow it.
   TODO: emit a diagnostic on unclosed if blocks for script debugging.
