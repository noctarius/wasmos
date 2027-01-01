# Agents Guide

Rules for agents working in `/Volumes/git/wasmos`: a minimal x86_64/aarch64 UEFI
boot + kernel hosting a WASM runtime: **WARP** (`libs/warp`, JIT/AOT, guests in
ring 3). acpi-bus evaluates ACPI with **uACPI** (`libs/uacpi`),
configured only through compile-time switches and override headers.

## Skills
`skills/` holds task playbooks (also exposed as `.claude/skills` and
`.agents/skills`). Load the matching one before starting that kind of task —
host calls, opcodes, errors, drivers, services, utilities, IDE targets,
regression tests, integration tests, build-and-run, kernel internals, shared
primitives, debugging, GitHub issues.

## Always Do
- Read `README.md` and `docs/ARCHITECTURE.md` at the start of a new task.
- Docs: `docs/ARCHITECTURE.md` is a stable index (structure, links,
  guardrails); `docs/architecture/*` describe current behavior; `README.md` is
  user-facing and changes only for significant features, never per-iteration.
  There is no status log: history is `git log`, open work is GitHub issues.
- Keep `libc` and its language wrappers in sync in the same change set. The
  wasm `libsys` runtime (`src/libsys/wasm`) is part of libc (`libc.a`,
  `libc.wlp`); keep it and native `libsys` (`src/libsys/native`) in sync too.
- Leave a `TODO(#N):`/`FIXME(#N):` at the source location of a known gap left in
  place. Track unfinished work as GitHub issues, labeled per
  `skills/wasmos-github-issues`; `docs/TASKS.md` is not appended to.
- Small, focused changes that preserve minimalism. Prefer `rg`, and
  `./configure` + `ninja`. Use `clang`/`lld` for UEFI targets (not AppleClang).
- Build logic lives in per-component `BUILD.py` manifests; toolchain flags
  shared by a target class live in `scripts/buildgen/toolchains.py`.

## Never Do
- No large frameworks or heavy dependencies; no new documentation files unless
  asked.
- Do not break the boot flow or kernel entry contract
  (`skills/wasmos-kernel-internals`).
- NEVER modify `libs/warp` or any other git-subtree dependency,
  except the patches listed in `libs/SANCTIONED_PATCHES.md`. A new exception
  needs the user's sanction, recorded there first.
- NEVER return a bare `-1` (or a deliberately unspecific code) across a
  subsystem boundary — host-call return, IPC reply code, any status a peer
  decodes. Return a generated packed code from `abi/errors.yaml` directly
  (codes are negative; never re-sign). Add a domain/code if none fits
  (`skills/wasmos-add-error`). Bare `-1` is fine only for internal helpers.
- Fix the boundary-crossing bare `-1`s in every file you touch, in the same
  change. If that would balloon the change, say so in the commit message and
  leave a `TODO` naming the exact sites.
- NEVER call a shared primitive (transfer buffers, DMA borrows, IPC endpoints,
  select sets, service classes, coroutines/futures, object tables) before
  reading the architecture document that owns its contract — the trigger is the
  SYMBOL you type, and reading the implementation is no substitute
  (`skills/wasmos-shared-primitives`). A doc/code disagreement is an issue, not
  permission to follow the code.
- NEVER design a cross-process interaction around the four IPC argument words.
  Anything that can grow, or more than a couple of values, goes in a request
  descriptor in a CLIENT-owned transfer buffer (`arg0=buffer_id, arg1=offset,
  arg2=size`). A shift/mask in an argument or a sibling opcode differing only in
  parameter encoding means it already outgrew them; "hot path" is not a reason
  (`skills/wasmos-add-opcode` §Step 0).
- NEVER add a table, cache, retry or special case to work around an error a
  primitive returns — you are holding it backwards; re-read its contract
  (`ALREADY_BORROWED` = buffer on the wrong side; the client owns it).
- NEVER add a new SYNCHRONOUS request/reply (`wasmos_ipc_call[_retry]`,
  send-then-`select_one`, `wasmos_sys_ipc_await_reply`) anywhere — a blocked
  service cannot serve the request its peer needs to reply, and PM→fs-manager
  closes that loop. Use a future, coroutine await, or deferred reply; convert
  existing sites in files you touch (#139). Rationale:
  `skills/wasmos-shared-primitives`.

## Code and Comments
- Minimal, explicit C/ASM; no unnecessary abstractions or macros; clarity over
  cleverness.
- Comments are reference documentation in present tense: what the code is,
  what it guarantees, its invariants (hardware/spec constraints, ordering,
  ownership/lifetime, units, locking, error semantics), citing the authority
  (spec section, `abi/` IDL, `docs/`).
- Forbidden: change narration (`now uses X`, `fixed ...`, `this used to ...`),
  addressing a reader or narrating reasoning (`note that we`, `let's`,
  `I chose`), self-assessment (`a bit hacky`, `probably fine`), restating the
  next statement. Rewrite stale comments; a stale comment is a defect.
- Deferred work is a `TODO:`/`FIXME:` phrased as the missing behavior and its
  consequence.

## Working Efficiently
Every turn re-reads the whole context, so cost is turns × context size. The
first two items are hard rules; the rest is judgment guided by that cost.
- NEVER wait in a `sleep`/`until`/`while` polling loop. Run long work (builds,
  test batteries, `gh run watch`, bench runs over ssh) with `run_in_background`,
  or wait for a condition with `Monitor`; the harness reports when it ends.
- Batch: send independent reads, searches and `git`/`gh` queries as parallel
  tool calls in ONE turn. Read a whole function or section in one call, not
  consecutive `sed -n` windows.
- One fresh subagent per phase (implement, review, review-fix, CI-fix); it
  hands back at a point named in its brief and is not resumed for the next one.
- Pick the subagent model by the work, the cheapest that does it well:
  `haiku` for lookups, fetches and mechanical search; `sonnet` for reading,
  sorting, docs, review-fix of small findings, CI/bench runs and routine code;
  `opus` for non-trivial implementation, concurrency, kernel and debugging
  work. `fable` only when the user asks for it.
- Delegate phases, not lookups. A subagent pays its own base context on every
  turn but keeps its file reads and tool output out of the caller's context.
  It pays off for self-contained work of more than a few steps (build and test
  loops, reading many files, an implementation phase), and more so the larger
  the caller's context already is. Quick lookups, decisions, and work that
  needs what the caller already holds are cheaper inline.
- A session grows like an agent does: when a task is done and the context is
  large, say so and suggest a new session instead of starting the next task.

## Build and Test
- `./configure out/default configs/<name>_defconfig`, then
  `ninja -C out/default`. One build directory per configuration; runtime and
  targets: `skills/wasmos-build-and-run`.
- Gates: `run-qemu-test` (boot check after changes), `run-kernel-unit-tests`,
  and `fmt-check` + `lint` (or `quality`) — always through the ninja targets,
  never `clang-format`/`clang-tidy` directly.
- `lint` refuses a new fixed-capacity array (`[FOO_MAX]`, `[8]`): use a
  growable table, or allowlist a size a spec/format/ABI fixes, naming it
  (`docs/BUILD_SYSTEM.md` "Fixed-capacity tables").
- Test/QEMU targets NEVER run in parallel locally — they share `<build-dir>/esp`.
- Every file under `tests/` belongs to exactly one battery in
  `tests/batteries.json` (`skills/wasmos-integration-test`).
- Debugging boot/runtime failures: `skills/wasmos-debugging`.

## Testing Policy
- Every bug fix owes a regression test, written FIRST: reproduce, write the
  test with a `Regression: #N` marker (open the issue first), confirm it is red
  on the unfixed tree for the bug's reason, then fix
  (`skills/wasmos-regression-test`).
- Tests verify runtime behavior, outputs, state transitions or API contracts —
  never source-text presence. Never fake a test or weaken one until it passes;
  if a bug cannot be reproduced on the host, test the nearest observable
  contract or say so in the commit and issue.
- Non-behavioral changes (comments, docs, formatting, pure renames) need no
  test run.

## Git
- Commit after each prompt iteration that changes files; never amend unless
  asked. `git add`/`git commit` are always allowed.
- Detailed commit messages (summary + meaningful body) with a
  `Co-authored-by:` trailer for agent commits.
- ALWAYS run `ninja -C <build-dir> run-qemu-test` before committing, and the
  full unit suite (including new tests) before declaring work complete.
