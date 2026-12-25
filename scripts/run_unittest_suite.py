#!/usr/bin/env python3
"""Run the integration suite, whole or one battery at a time.

Batteries are declared in tests/batteries.json and partition the suite by
subsystem, one per CI runner. This script is one of that manifest's two
consumers; .github/workflows/ci.yml builds its matrix from the same file.

Modes:
    (no args)              run everything discovered under --start-dir
    --battery NAME         run only that battery's files
    --list-batteries       print the battery names, one per line
    --matrix               print the CI matrix as JSON: one cell per QEMU
                           battery PER (ARCH, RUNTIME), one per host
                           battery; a QEMU cell carries self_hosted,
                           true when tests/batteries.json lists it there
    --host-matrix          print the CI build/test hosts as JSON: one cell per
                           host that has a CI runner (hosts without one are
                           tested locally only)
    --verify-batteries     fail unless every discovered file is in exactly one
                           battery, every listed file exists, every runtime
                           names an existing defconfig of its architecture,
                           and every self_hosted entry names an aarch64 cell

--verify-batteries is the guard that makes named batteries safe. A numeric
i-of-N shard covers every file by construction; a named battery does not, so a
newly added test could belong to nothing and never run with no one the wiser.
It boots nothing, so the quality gate can run it.

WASMOS_TEST_BATTERY selects a battery when --battery is not passed, so the
existing ninja targets can be driven per battery from the environment without
threading a new argument through them. WASMOS_TEST_RESULTS names a JSON file
that receives every test's outcome (scripts/unittest_results.py), the input of
scripts/ci_test_report.py.
"""

import argparse
import json
import os
import subprocess
import sys

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MANIFEST = os.path.join(REPO_ROOT, "tests", "batteries.json")


def load_manifest():
    with open(MANIFEST, "r", encoding="utf-8") as f:
        return json.load(f)


def load_batteries():
    return load_manifest()["batteries"]


def load_arches(manifest=None):
    """The target architectures, each with the runtimes its QEMU batteries run
    under, every runtime as {"defconfig": NAME}; the manifest lists each as a
    bare defconfig name. An entry that is not a string comes back as
    {"invalid": ENTRY}: matrix_cells skips it and verify_axes refuses it.

    A manifest that predates the architecture axis lists its runtimes at the
    top level; they are x86_64's. One that predates the runtime axis too means
    "just the default build".
    """
    if manifest is None:
        manifest = load_manifest()
    arches = manifest.get("arches")
    if arches is None:
        arches = [{"name": "x86_64", "runtimes": manifest.get("runtimes", [])}]
    return [
        dict(
            a,
            runtimes=[
                {"defconfig": r} if isinstance(r, str) else {"invalid": r}
                for r in a.get("runtimes", [])
            ],
        )
        for a in arches
    ]


def load_self_hosted(manifest):
    """The QEMU cells that run on the self-hosted KVM runners, each as
    {"battery": NAME, "runtime": DEFCONFIG}; none when the manifest has no
    self_hosted list."""
    return manifest.get("self_hosted", [])


# The architecture of the self-hosted runners' KVM: a cell of any other
# architecture would run there under TCG, slower than on a hosted runner.
SELF_HOSTED_ARCH = "aarch64"


def verify_self_hosted(manifest):
    """Problems with the self_hosted list: an entry that is not exactly
    {battery, runtime}, names no cell of the matrix, names a cell of an
    architecture the self-hosted runners cannot accelerate, or repeats one."""
    problems = []
    cells = {
        (c["battery"], c["runtime"]): c["arch"]
        for c in matrix_cells(dict(manifest, self_hosted=[]))
        if c.get("runtime")
    }
    seen = set()
    for entry in load_self_hosted(manifest):
        if not isinstance(entry, dict) or set(entry) != {"battery", "runtime"}:
            problems.append(
                f"self_hosted entry {entry!r} is not exactly {{battery, runtime}}"
            )
            continue
        key = (entry["battery"], entry["runtime"])
        if key in seen:
            problems.append(f"self_hosted lists {key[0]} ({key[1]}) twice")
        seen.add(key)
        arch = cells.get(key)
        if arch is None:
            problems.append(
                f"self_hosted lists {key[0]} ({key[1]}), which is no QEMU cell "
                "of the matrix"
            )
        elif arch != SELF_HOSTED_ARCH:
            problems.append(
                f"self_hosted lists {key[0]} ({key[1]}), an {arch} cell; the "
                f"self-hosted runners accelerate {SELF_HOSTED_ARCH} only"
            )
    return problems


def matrix_cells(manifest):
    """The CI matrix: one cell per QEMU battery per (arch, runtime), one per
    host battery.

    A host battery boots nothing, so it has neither axis and appears once, as
    does a QEMU battery of a manifest without runtimes.

    QEMU cells are listed architecture by architecture, in the manifest's
    `arches` order and then battery order. CI queues them in this order, so
    when the matrix exceeds the runners available, the architecture listed
    first (the slowest one, aarch64 under TCG) starts first.
    """
    arches = load_arches(manifest)
    self_hosted = {
        (c.get("battery"), c.get("runtime")) for c in load_self_hosted(manifest)
    }
    cells = []
    qemu = []
    for b in manifest["batteries"]:
        if not b["needs_qemu"] or not any(a["runtimes"] for a in arches):
            cells.append({"battery": b["name"], "needs_qemu": b["needs_qemu"]})
        else:
            qemu.append(b)
    for a in arches:
        for r in a["runtimes"]:
            if "invalid" in r:
                continue  # refused by verify_axes
            for b in qemu:
                cells.append(
                    {
                        "battery": b["name"],
                        "needs_qemu": True,
                        "arch": a["name"],
                        "runtime": r["defconfig"],
                        "self_hosted": (b["name"], r["defconfig"]) in self_hosted,
                    }
                )
    return cells


# The keys a battery may carry; anything else is a typo or a retired key that
# would otherwise be ignored silently ("needsQemu" for needs_qemu).
BATTERY_KEYS = ("name", "description", "needs_qemu", "files")


def verify_axes(manifest, configs_dir):
    """Problems with the runtime axis: a runtime that is not a bare defconfig
    name, a missing defconfig or one of another architecture, and unknown
    battery keys."""
    problems = []
    for a in load_arches(manifest):
        for r in a["runtimes"]:
            if "invalid" in r:
                problems.append(
                    f"runtime {r['invalid']!r} on {a['name']} is not a bare "
                    "defconfig name"
                )
                continue
            if not r["defconfig"].startswith(f"{a['name']}_"):
                problems.append(
                    f"runtime '{r['defconfig']}' is listed under {a['name']} "
                    f"but is not a {a['name']}_* defconfig"
                )
            cfg = os.path.join(configs_dir, f"{r['defconfig']}_defconfig")
            if not os.path.isfile(cfg):
                problems.append(
                    f"runtime '{r['defconfig']}' on {a['name']} names no "
                    f"configs/{r['defconfig']}_defconfig"
                )
    for b in manifest["batteries"]:
        unknown = sorted(set(b) - set(BATTERY_KEYS))
        if unknown:
            problems.append(
                f"battery '{b.get('name')}' has unknown keys {', '.join(unknown)}"
            )
    return problems


def load_hosts():
    """The machines builds and host tests run on, each with its CI runner. A
    manifest without the axis means the one x86_64 Linux runner."""
    return load_manifest().get(
        "hosts", [{"name": "x86_64-linux", "runner": "ubuntu-24.04"}]
    )


def discovered_files(start_dir):
    d = start_dir if os.path.isabs(start_dir) else os.path.join(REPO_ROOT, start_dir)
    return sorted(
        f for f in os.listdir(d) if f.startswith("test_") and f.endswith(".py")
    )


def verify(start_dir):
    """Every discovered file in exactly one battery, every listed file present,
    and a consistent runtime axis (verify_axes)."""
    manifest = load_manifest()
    batteries = manifest["batteries"]
    listed = {}
    problems = verify_axes(manifest, os.path.join(REPO_ROOT, "configs"))
    problems += verify_self_hosted(manifest)
    for b in batteries:
        for f in b["files"]:
            if f in listed:
                problems.append(f"{f} is in both '{listed[f]}' and '{b['name']}'")
            listed[f] = b["name"]
    found = set(discovered_files(start_dir))
    for f in sorted(found - set(listed)):
        problems.append(f"{f} exists but is in no battery — it would never run")
    for f in sorted(set(listed) - found):
        problems.append(f"{f} is in battery '{listed[f]}' but does not exist")
    if problems:
        for p in problems:
            print(f"batteries: {p}", file=sys.stderr)
        print(
            "batteries: fix tests/batteries.json — every test file belongs to "
            "exactly one battery, and every runtime names a defconfig",
            file=sys.stderr,
        )
        return 1
    print(
        f"batteries: {len(found)} test files across {len(batteries)} batteries, "
        "each in exactly one"
    )
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Run unittest suite with deterministic status markers."
    )
    parser.add_argument("--start-dir", default="tests")
    parser.add_argument("--battery", default=os.environ.get("WASMOS_TEST_BATTERY", ""))
    parser.add_argument("--list-batteries", action="store_true")
    parser.add_argument("--matrix", action="store_true")
    parser.add_argument("--host-matrix", action="store_true")
    parser.add_argument("--verify-batteries", action="store_true")
    args = parser.parse_args()

    if args.list_batteries:
        for b in load_batteries():
            print(b["name"])
        return 0
    if args.matrix:
        # Emitting the cells here rather than in the workflow keeps
        # tests/batteries.json the only place any axis is written down.
        print(json.dumps(matrix_cells(load_manifest())))
        return 0
    if args.host_matrix:
        print(json.dumps([h for h in load_hosts() if h.get("runner")]))
        return 0
    if args.verify_batteries:
        return verify(args.start_dir)

    # With WASMOS_TEST_RESULTS set, the tests run through unittest_results.py,
    # which behaves as `python -m unittest` and also writes every outcome to
    # that file for scripts/ci_test_report.py.
    results = os.environ.get("WASMOS_TEST_RESULTS", "")
    if results:
        cmd = [
            sys.executable,
            os.path.join(REPO_ROOT, "scripts", "unittest_results.py"),
            "--results",
            results,
        ]
    else:
        cmd = [sys.executable, "-m", "unittest"]
    label = "cli suite"
    if args.battery:
        names = [b["name"] for b in load_batteries()]
        battery = next((b for b in load_batteries() if b["name"] == args.battery), None)
        if battery is None:
            print(
                f"[test] unknown battery '{args.battery}' (have: {', '.join(names)})",
                file=sys.stderr,
            )
            return 2
        label = f"battery {battery['name']}"
        # Module paths, so unittest imports them the same way discovery does.
        cmd += [f"{args.start_dir}.{f[:-3]}" for f in battery["files"]]
    else:
        cmd += ["discover", "-s", args.start_dir]

    rc = subprocess.call(cmd)
    if rc == 0:
        print(f"[test] {label} status ok")
        return 0
    print(f"[test] {label} status failed")
    return rc


if __name__ == "__main__":
    raise SystemExit(main())
