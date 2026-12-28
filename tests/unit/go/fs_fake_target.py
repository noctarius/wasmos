#!/usr/bin/env python3
"""Write the TinyGo target of the Go binding's fs test: the WASMOS target
(`wasmos-tinygo --emit-target-json`) with fs_wasm.c, the libsys fs layer,
replaced by fs_call_fake.c, a recording stand-in for its synchronous fs client
(test_fs_request.go). TinyGo resolves `extra-files` relative to TINYGOROOT,
so the fake's path is written relative to it.

Usage: fs_fake_target.py <target.json> <out.json> <fake.c> <tinygo>
"""

import json
import os
import subprocess
import sys


def main() -> int:
    target, out, fake, tinygo = sys.argv[1:5]
    root = subprocess.run(
        [tinygo, "env", "TINYGOROOT"], check=True, capture_output=True, text=True
    ).stdout.strip()
    with open(target, encoding="utf-8") as handle:
        spec = json.load(handle)
    files = spec["extra-files"]
    layer = [f for f in files if os.path.basename(f) == "fs_wasm.c"]
    if len(layer) != 1:
        print(
            f"fs_fake_target.py: {target} names fs_wasm.c {len(layer)} times",
            file=sys.stderr,
        )
        return 1
    files[files.index(layer[0])] = os.path.relpath(os.path.abspath(fake), root)
    with open(out, "w", encoding="utf-8") as handle:
        json.dump(spec, handle, indent=2)
    return 0


if __name__ == "__main__":
    sys.exit(main())
