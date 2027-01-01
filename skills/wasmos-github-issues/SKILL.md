---
name: wasmos-github-issues
description: File, label and close WASMOS GitHub issues — issue type (Bug/Feature/Task), exactly one priority P0-P3 and what each means, area/arch/runtime labels, the security/flaky/blocked/needs-design flags, TODO(#N) source markers, and closing from the fixing PR. Use whenever opening an issue for unfinished work, a bug, or a flake.
---

# WASMOS: GitHub Issues

Unfinished work is tracked as GitHub issues. `docs/TASKS.md` only maps the
former task list to issue numbers and is not appended to.

## Labeling an issue

- **Issue type** — Bug, Feature, or Task. A Task also gets exactly one of
  `enhancement`, `cleanup`, `test` or `documentation`.
- **Exactly one priority:**
  - `P0` — broken on a default path, guest-reachable, or a red gate.
  - `P1` — memory-unsafe, an unenforced security check, data loss, or blocks a
    committed direction.
  - `P2` — should be fixed.
  - `P3` — opportunistic.
- **`area:*`** — what it touches.
- **`arch:*` / `runtime:*`** — only when the issue is specific to one.
- **Flags** — `security`, `flaky`, `blocked`, `needs-design` where they apply.

## Linking code and issues

- A known gap left in place gets a `TODO(#123): ...` or `FIXME(#123): ...` at
  the exact source location, phrased as the missing behavior and its
  consequence.
- A regression test names its issue in a `Regression: #123` marker
  (`skills/wasmos-regression-test`).
- A doc that disagrees with the code is an issue (Bug, or Task with
  `documentation`), not permission to follow the code.

## Closing

Close an issue from the fixing PR (`Fixes #123`).

GitHub closes an issue on merge for any closing keyword in the commit or PR
body, including prose such as "left to X (Closes #N)". Work a PR only defers
is referenced as `Part of #N`.

## Traps

- A 502 from issue creation does not mean no issue was created: list recent
  issues before retrying.
- GitHub starts no `pull_request` workflows while the PR conflicts with main
  (the checks read "never started"); rebase first.
- After pushing review fixes, confirm the PR head is the pushed commit
  (`gh api repos/<owner>/<repo>/pulls/<n> --jq .head.sha`); a missed push event
  leaves CI running against the old head.
