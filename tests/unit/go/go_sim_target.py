#!/usr/bin/env python3
"""Write the TinyGo target of the Go fs-layer test (test_fs_layer.go): the
WASMOS target (`wasmos-tinygo --emit-target-json`), whose extra-files carry
the real libsys fs layer, channel library and C heap, with chan_wasm.c -- the
channel library's kernel ops over the host calls -- replaced by the simulated
kernel and stub fs-manager of the C host tests (chan_sim.c, chan_loop_host.c,
fs_chan_host.c), which define the host calls those sources reach. TinyGo
resolves `extra-files` relative to TINYGOROOT, so every added path is written
relative to it; `-I` directories are added to cflags.

Usage: go_sim_target.py <target.json> <out.json> <tinygo> <file.c>... [-I<dir>]...
"""

import json
import os
import subprocess
import sys


def main() -> int:
    target, out, tinygo = sys.argv[1:4]
    rest = sys.argv[4:]
    sources = [a for a in rest if not a.startswith("-I")]
    includes = [a for a in rest if a.startswith("-I")]
    root = subprocess.run(
        [tinygo, "env", "TINYGOROOT"], check=True, capture_output=True, text=True
    ).stdout.strip()
    with open(target, encoding="utf-8") as handle:
        spec = json.load(handle)
    files = spec["extra-files"]
    ops = [f for f in files if os.path.basename(f) == "chan_wasm.c"]
    if len(ops) != 1:
        print(
            f"go_sim_target.py: {target} names chan_wasm.c {len(ops)} times",
            file=sys.stderr,
        )
        return 1
    files.remove(ops[0])
    files += [os.path.relpath(os.path.abspath(s), root) for s in sources]
    spec["cflags"] = spec.get("cflags", []) + includes
    with open(out, "w", encoding="utf-8") as handle:
        json.dump(spec, handle, indent=2)
    return 0


if __name__ == "__main__":
    sys.exit(main())
