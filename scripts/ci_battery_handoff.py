#!/usr/bin/env python3
"""Run a QEMU battery from a tree built on another machine.

CI builds a self-hosted cell (tests/batteries.json, self_hosted) on a
GitHub-hosted runner and runs its battery on a self-hosted one that has QEMU
and Python but no build toolchain. `ninja run-qemu-cli-test` cannot run there:
ninja would re-check, and rebuild, a tree whose toolchain paths name the build
host. This script carries the target's command across instead.

    inputs BUILD_DIR print run-qemu-cli-test's inputs, one per line: what the
                     build host builds so that the battery finds its tree
    save BUILD_DIR   read run-qemu-cli-test's command from BUILD_DIR's ninja
                     file and write it to BUILD_DIR/run-env.json: the
                     environment the target sets (scripts/system/BUILD.py,
                     run_targets) and its argv, each path under the repository
                     root stored relative to it
    run BUILD_DIR    run that command from the repository root of this
                     checkout, with the stored paths resolved against it;
                     refused (status 2) when run-env.json is unreadable, or a
                     stored path, a tree file the harness reads (.config,
                     wasmos-plan.json) or an absolute firmware or emulator path
                     is missing

A variable set non-empty in the environment of `run` overrides the stored one:
the running host names its own firmware (WASMOS_OVMF_CODE) and emulator
(WASMOS_QEMU), which differ from the build host's. An empty one does not, so a
workflow can set a variable on one kind of runner and leave it empty on
another. `run` also sets
WASMOS_TEST_PREBUILT=1, which a test that needs the build toolchain at run time
reads to skip (tests/test_ring3_smoke_target.py), and exits with the battery's
status.
"""

import argparse
import json
import os
import shlex
import subprocess
import sys

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TARGET = "run-qemu-cli-test"
ENV_FILE = "run-env.json"


def _relative(value, root):
    """value relative to root when it is root or a path under it, else value."""
    if os.path.isabs(value):
        rel = os.path.relpath(value, root)
        if rel != os.pardir and not rel.startswith(os.pardir + os.sep):
            return {"path": rel}
    return value


def _resolve(value, root):
    return os.path.join(root, value["path"]) if isinstance(value, dict) else value


def parse_command(command, root):
    """The environment and argv of a ninja run target's command line,
    `cd ROOT && NAME=VALUE ... PROGRAM ARGS...`, with paths under root made
    relative to it."""
    words = shlex.split(command)
    if len(words) >= 3 and words[0] == "cd" and words[2] == "&&":
        words = words[3:]
    env = {}
    while words and "=" in words[0] and words[0].split("=", 1)[0].isidentifier():
        name, value = words.pop(0).split("=", 1)
        env[name] = _relative(value, root)
    if not words:
        raise ValueError(f"no program in command: {command!r}")
    return {"env": env, "argv": [_relative(w, root) for w in words]}


def target_inputs(query):
    """The input paths in `ninja -t query TARGET` output: the indented lines
    under "input:", each with its "|" (implicit) or "||" (order-only) marker
    stripped. The rule name on the "input:" line itself is not an input."""
    inputs, inside = [], False
    for line in query.splitlines():
        stripped = line.strip()
        if stripped.startswith("input:"):
            inside = True
        elif stripped.startswith("outputs:"):
            inside = False
        elif inside and stripped:
            inputs.append(stripped.lstrip("|").strip())
    return inputs


def inputs(build_dir):
    out = subprocess.run(
        ["ninja", "-C", build_dir, "-t", "query", TARGET],
        check=True,
        capture_output=True,
        text=True,
    ).stdout
    found = target_inputs(out)
    if not found:
        raise SystemExit(f"ninja lists no inputs of {TARGET} in {build_dir}")
    print("\n".join(found))
    return 0


def save(build_dir):
    out = subprocess.run(
        ["ninja", "-C", build_dir, "-t", "commands", TARGET],
        check=True,
        capture_output=True,
        text=True,
    ).stdout
    # -t commands lists the target's inputs' commands first; its own is last.
    lines = [line for line in out.splitlines() if line.strip()]
    if not lines:
        raise SystemExit(f"ninja knows no command for {TARGET} in {build_dir}")
    spec = parse_command(lines[-1], REPO_ROOT)
    path = os.path.join(build_dir, ENV_FILE)
    with open(path, "w", encoding="utf-8") as f:
        json.dump(spec, f, indent=2, sort_keys=True)
    print(f"{path}: {len(spec['env'])} variables, argv {spec['argv']}")
    return 0


# Files of the build directory the harness reads besides the target's own
# paths (scripts/qemu_test_framework.py: build_config_enabled,
# switched_off_packages). Without them every configuration check reads "off"
# and every package "present", and tests skip or fail for the wrong reason.
TREE_FILES = (".config", "wasmos-plan.json", "examples-plan.json")


def battery_env(spec, root, environ):
    """The environment the battery runs with: `environ`, and each stored
    variable it does not set non-empty, paths resolved against root."""
    env = dict(environ)
    for name, value in spec["env"].items():
        if not env.get(name):
            env[name] = _resolve(value, root)
    return env


def missing_paths(spec, root, build_dir, env):
    """The paths a battery needs that do not exist: every root-relative path
    in the stored environment, TREE_FILES, and every absolute path among the
    stored variables' values in `env` (the firmware, an emulator named by
    path), whether stored or set by the running host."""
    wanted = [_resolve(v, root) for v in spec["env"].values() if isinstance(v, dict)]
    wanted += [os.path.join(build_dir, f) for f in TREE_FILES]
    wanted += [env[n] for n in spec["env"] if os.path.isabs(env.get(n, ""))]
    return sorted({p for p in wanted if not os.path.exists(p)})


def run(build_dir):
    path = os.path.join(build_dir, ENV_FILE)
    try:
        with open(path, "r", encoding="utf-8") as f:
            spec = json.load(f)
    except (OSError, ValueError) as exc:
        print(f"ci_battery_handoff: no usable {path}: {exc}", file=sys.stderr)
        return 2
    env = battery_env(spec, REPO_ROOT, os.environ)
    missing = missing_paths(spec, REPO_ROOT, build_dir, env)
    if missing:
        print("ci_battery_handoff: missing " + ", ".join(missing), file=sys.stderr)
        return 2
    env["WASMOS_TEST_PREBUILT"] = "1"
    # The stored interpreter is the build host's; this host's runs the battery.
    argv = [sys.executable] + [_resolve(w, REPO_ROOT) for w in spec["argv"][1:]]
    return subprocess.call(argv, cwd=REPO_ROOT, env=env)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("mode", choices=("inputs", "save", "run"))
    parser.add_argument("build_dir")
    args = parser.parse_args()
    build_dir = os.path.abspath(args.build_dir)
    return {"inputs": inputs, "save": save, "run": run}[args.mode](build_dir)


if __name__ == "__main__":
    raise SystemExit(main())
