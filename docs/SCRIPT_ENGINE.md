# WASMOS Script Engine

The script engine (`src/libc/src/script.c`) is a minimal line-oriented interpreter
used by sysinit for `sysinit.rc`, by the CLI `script`/`source` commands, and by
the `wamos-script` host that runs `#!wamos-script` files.  It has no loops or
functions; its purpose is conditional spawning, variable substitution, and
synchronisation with the service registry.

The interpreter parses and expands; a **host** supplies a hook per command
(`wasmos_script_ops_t`), so what a command waits for and what a failure means
differ by host:

| Command    | sysinit | CLI | `wamos-script` |
|------------|---------|-----|----------------|
| `start`    | waits for the child's ready notification, at most 30 s; resends while the process manager answers busy; a failure fails the script | continues at a service's or driver's READY (or its exit), at the spawn reply for an app; a failure is ignored | spawns only; a failure is ignored |
| `spawn`    | continues once the process manager accepted the spawn; resends while it answers busy | as `start`: continues at a service's or driver's READY (or its exit), at the spawn reply for an app; a failure is ignored | spawns |
| `wait-svc` | waits at most 30 s, then logs and continues | waits at most 5 s, then continues | up to 256 lookups, then continues |
| `service`  | submits the unit to the supervisor | ignored | ignored |
| `export`   | also written to sysinit's kernel environment | script state; `source` copies it back to the shell | script state only |

sysinit and the CLI step the interpreter from their event loops
(`wasmos_script_runner_step`): a command that waits is completed by the reply or
event it waits for, and the host serves its loop meanwhile.  sysinit treats a
script failure as fatal: it logs `[sysinit] script failed or not found` and
stalls.  `wamos-script` runs the script synchronously.

## Syntax rules

- One command per line.
- Lines beginning with `#` are comments and are ignored.
- Blank lines are ignored.
- Leading and trailing whitespace is stripped from every line.
- Maximum line length: 254 characters.  The line buffer holds 256 bytes
  (`WASMOS_SCRIPT_LINE_MAX`) including the newline and the terminator; the rest
  of a longer line is read as a further line.
- An unrecognised command is ignored.

## Variable expansion

`${NAME}` is replaced with the value of variable `NAME` before a command is
executed.  The lookup order is: locals first, then exports.  Unknown variables
expand to an empty string (no error).

The special variable `${?}` expands to the exit code of the last `exec` (decimal,
may be negative); a `script` child hands its own value back when it ends.  No
other command changes it.

Expansion happens on every argument field of every command.  The arguments of an
`exec` are expanded as text and then split, so a value holding a space or a quote
is split again (#548).

## Commands

### `start <path>`

Spawn the app at `<path>` and, under sysinit, **block until it reports ready**
(`PROC_IPC_NOTIFY_READY`).  If the service fails to start the script aborts with
a fatal error.

```
start /wasmos/system/services/myservice.wap
```

Use `start` for a one-off service that must be fully initialised before the next
line runs and needs no supervision; `service` is the command for a long-running
one.

### `spawn <path>`

Spawn the app at `<path>` and **continue** without waiting for it.  A failure
does not fail the script.

```
spawn /wasmos/apps/calculator.wap
```

Use `spawn` for background services or apps that don't need to signal readiness
before subsequent commands proceed.

### `service <unit spec>`

Hand a unit to the supervisor, which spawns it, watches it and restarts it by its
policy.  The rest of the line is the spec of `SUPERVISOR_IPC_SUBMIT_REQ`
(`abi/opcodes.yaml`):

```
service <unit> <path> [restart=never|on-failure|always]
                      [class=optional|required|critical] [tty=<slot>]
                      [probe=<seconds>] [parent=<unit>] [-- <args>]
```

`<unit>` is `template` or `template@instance`.  The script continues once the
supervisor has **accepted** the unit, not once it runs; a refused unit is logged
and the script goes on.  Only sysinit implements the hook.

```
service gfxcomp /wasmos/system/services/gfxcomp.wap class=required
service cli@tty1 /wasmos/system/services/cli.wap restart=always class=required tty=1
```

### `exec <path> [args]`

Spawn the app at `<path>`, pass optional whitespace-separated `args`, and
**block until the process exits** (a service or driver included: its READY does
not end an `exec`).  The exit code is stored in `${?}`.  When the
process cannot be spawned, `${?}` is the packed code of the failure in the CLI
(`abi/errors.yaml`; `fs.NOT_FOUND` for a command that does not exist) and `-1`
in `wamos-script`; the script continues either way.

```
exec /boot/tools/check-hw.wap --probe
if ${?} == 0 then
    echo "hardware ok"
endif
```

### `wait-svc <name>`

**Block until a service endpoint named `<name>` is registered** in the service
registry, bounded per host as in the table above.  sysinit waits on a name watch
rather than polling.  The script continues after an expired wait.

```
service gfxcomp /wasmos/system/services/gfxcomp.wap class=required
wait-svc gfx
spawn /wasmos/apps/calculator.wap
```

Use `wait-svc` after a `service` or `spawn` when the next command needs the
service to be reachable.

### `echo [-n] [-e|-E] [--] <text>`

Print `<text>` to the console after variable expansion.

| Flag | Effect                                                         |
|------|----------------------------------------------------------------|
| `-n` | Omit the trailing newline                                      |
| `-e` | Interpret backslash escapes (`\n \t \r \a \b \f \v`, `\e` = ESC) |
| `-E` | Disable escape interpretation (default)                        |
| `--` | Stop flag parsing; everything after is literal text            |

Quoting inside `<text>`:

- `'single quotes'` — literal; no expansion, no escapes.
- `"double quotes"` — allows `${VAR}` expansion; a backslash yields the next
  character (`\\`, `\"`), or its escape under `-e`.
- Backslash outside quotes behaves the same.

Unquoted runs of blanks collapse to one space.  A line with an unterminated
quote, or whose expansion exceeds 255 characters, prints nothing.

```
echo "booting ${RELEASE}"
echo -n "progress: "
echo -e "line1\nline2"
```

### `export NAME=value`

Set variable `NAME` to `value` in the export scope, which `script` children copy.
Under sysinit it is also **published to the kernel environment store**
(`wasmos_env_set`), so spawned processes inherit it.  The value is
variable-expanded before being stored.  Double-quoted values have their
surrounding quotes stripped.  An empty value deletes the variable.

```
export DISPLAY_MODE=1280x720
export FLAGS="${FLAGS} --verbose"
```

### `set NAME=value`

Set a **local** variable visible only within the current script run.  Not
inherited by child scripts or spawned processes.

```
set TMP=/boot/tmp
```

### `script <path>`

Run the script at `<path>` in a **child context**.  The child inherits exported
variables but not locals.  Variables set or exported inside the child do not
propagate back.  `${?}` is set to the child's `${?}` on return.  A file that
cannot be opened, or a failure inside the child, fails the calling script.

```
script /boot/scripts/detect-hw.rc
```

### `source <path>` / `. <path>`

Run the script at `<path>` **in the current context**.  All variables (locals
and exports) are shared; changes made inside the sourced file are visible after
it returns.  A file that cannot be opened fails the script.

```
source /boot/lib/common.rc
. /boot/lib/common.rc   # identical
```

## Conditionals

```
if <condition> then
    ...
else
    ...
endif
```

`then` ends the `if` line; without it the condition is false.  `else` is
optional.  Conditionals may nest to any depth; a second `else` in one block is
ignored for the first 64 levels (`WASMOS_SCRIPT_IF_DEPTH`) and not tracked
beyond.  Each `if` must have a matching `endif`; a missing one is not reported,
and in a `source`d file it leaks into the caller.

### Conditions

**File test**

```
if -f /wasmos/system/services/fontsvc.wap then
    start /wasmos/system/services/fontsvc.wap
endif
```

`-f <path>` — true if the path exists and is not a directory.  
`-d <path>` — true if the path is a directory.

**Comparison**

Both sides are variable-expanded before comparison.  If both sides parse as
integers the comparison is numeric; otherwise only `==` and `!=` are available
and they compare as strings.  A condition with no operator is false.  Quotes are
not interpreted.

| Operator | Meaning                              |
|----------|--------------------------------------|
| `==`     | equal                                |
| `!=`     | not equal                            |
| `<`      | less than (numeric only)             |
| `>`      | greater than (numeric only)          |
| `<=`     | less than or equal (numeric only)    |
| `>=`     | greater than or equal (numeric only) |

```
if ${?} == 0 then
    echo "ok"
else
    echo "failed: ${?}"
endif

if ${COUNT} >= 3 then
    echo "retry limit reached"
endif
```

**Negation**

Prefix any condition with `!` to invert it.

```
if ! -f /wasmos/apps/optional.wap then
    echo "optional app not present, skipping"
endif
```

## Variable scoping

| Declared with | Visible in current script | Inherited by `script` child | Inherited by `source` | Inherited by spawned processes |
|---------------|---------------------------|-----------------------------|-----------------------|--------------------------------|
| `set`         | yes                       | no                          | yes (same context)    | no                             |
| `export`      | yes                       | yes                         | yes (same context)    | yes, under sysinit             |

## Limits

| Limit                               | Constant (`wasmos/script.h`) | Value |
|-------------------------------------|------------------------------|-------|
| Line buffer, newline and terminator included | `WASMOS_SCRIPT_LINE_MAX` = 256 | 254 characters |
| Tracked `else` depth                | `WASMOS_SCRIPT_IF_DEPTH`       | 64 levels |
| Nested `script`/`source` files, the top one included | `WASMOS_SCRIPT_NEST_MAX` | 8 |
| Variable name length                | `WASMOS_SCRIPT_ENV_NAME_MAX` = 33 | 32 characters; a longer name is ignored |
| Variable value length               | `WASMOS_SCRIPT_ENV_VAL_MAX` = 256 | 255 characters, the CLI's `CLI_ENV_VALUE_MAX`; the value as written is cut there, and an assignment whose expansion exceeds it is ignored |

## Hosting the Interpreter

`wasmos_script_run(state, ops, path)` runs a file to completion and returns `0`
or a packed code of the `script` error domain (`abi/errors.yaml`:
`WASMOS_ERR_SCRIPT_CANNOT_OPEN`, `_NEST_TOO_DEEP`, `_COMMAND_FAILED`,
`_HOOK_PENDING`, `_BAD_ARGS`).  A host that must not block drives a
`wasmos_script_runner_t`:

```c
int     wasmos_script_runner_start(runner, state, ops, path);  /* 0 or a packed code */
int     wasmos_script_runner_step(runner);                     /* one line */
void    wasmos_script_runner_complete(runner, rc, exit_code);  /* finish a pending command */
int32_t wasmos_script_runner_feed(runner, data, len);          /* text of a host-loaded file */
void    wasmos_script_runner_abort(runner);                    /* close files, dispose children */
```

`step` returns `WASMOS_SCRIPT_STEP_ERROR` (-1), `_DONE` (0), `_PENDING` (1) or
`_MORE` (2); after `_ERROR`, `runner->error` names the failure.  A hook that
finishes later returns `WASMOS_SCRIPT_HOOK_PENDING` (1); the runner then stays
pending until `complete()`.  `wasmos_script_run` fails the script when a hook
goes pending.

A host with an event loop reads the script files itself: `on_load` opens a file
and starts reading it, `on_read` reads more of it, and `on_unload` closes it.
The host feeds the text as it arrives (`feed` with `len` > 0), then its end
(`len` 0) or a read failure (a negative packed code).  A line runs as soon as it
is whole -- at its newline, at `WASMOS_SCRIPT_LINE_MAX - 1` bytes, or at the end
of the file -- and the runner asks for more only when it holds no whole line,
so a file that never ends (`/dev/tty`) runs line by line.

`on_start`, `on_spawn`, `on_exec` and `on_wait_svc` are called without a NULL
check, so a host supplies all four.  `on_service`, `on_export` and the echo hooks
are optional; `on_echo_ex`, which carries the newline flag, takes precedence over
`on_echo`.  sysinit supplies only `on_echo`, so `echo -n` still ends the line
there.  Arguments passed to a hook are valid only during the call.

## Example: sysinit.rc

Abridged from `scripts/system/sysinit.rc`:

```sh
echo "Starting system services..."

service vt /wasmos/system/services/vt.wap class=required

service keyring /wasmos/system/services/keyring.wap class=required
wait-svc keyring

exec /wasmos/system/utils/mkdir.wap -p /var/log /tmp
if -f /wasmos/system/services/logger.wap then
    service logger /wasmos/system/services/logger.wap
endif

if -f /wasmos/system/services/fontsvc.wap then
    service fontsvc /wasmos/system/services/fontsvc.wap
endif

service gfxcomp /wasmos/system/services/gfxcomp.wap class=required
wait-svc gfx

export APP_PATH=/wasmos/apps:/wasmos/examples:/wasmos/system/utils

if -f /wasmos/apps/calculator.wap then
    spawn /wasmos/apps/calculator.wap
endif

service cli@tty1 /wasmos/system/services/cli.wap restart=always class=required tty=1
```

## Source locations

| File                               | Role                                       |
|------------------------------------|--------------------------------------------|
| `src/services/sysinit/init.c`      | sysinit's hooks and event loop             |
| `src/services/cli/cli.c`           | The CLI's hooks (`cli_script_on_*`)        |
| `src/services/wasmos_script/wamos_script.c` | The `#!wamos-script` host, started by `src/services/wasmos_script_broker/` (doc 13) |
| `src/libc/include/wasmos/script.h` | Public API and state types                 |
| `src/libc/src/script.c`            | Interpreter implementation                 |
| `scripts/system/sysinit.rc`        | Boot-time startup script (source of truth) |
