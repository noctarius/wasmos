#!/usr/bin/env python3
"""Print the libraries a fixed-layout main module's link set takes the C library
from: the manifest's [libraries] needed list, one soname per word, followed by
libc.wlp when the list does not name it but a named library in the sysroot
needs it (its dylink.0 NEEDED list holds libc.wlp).

The SDK drivers (scripts/sdk/wasmos-{clang,rustc,zig,tinygo}) key the C library
and the service runtime on libc.wlp in this list: a module whose link set loads
libc.wlp, directly or through libcbor.wlp, libvg.wlp or libui.wlp, links no
libc.a and no runtime of its own, so the link set holds one libc and one
service runtime (docs/architecture/41-dynamic-libraries.md). A library outside
the sysroot is not read; its dependencies are the developer's to name.

usage: sdk_needed.py <manifest> <sysroot libdir>
"""

import os
import sys
import tomllib

# The SDK tree stays as staged: no __pycache__ beside the script.
sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from wasm_inspect import parse_wasm  # noqa: E402

LIBC = "libc.wlp"


def main() -> int:
    manifest, libdir = sys.argv[1], sys.argv[2]
    with open(manifest, "rb") as f:
        needed = tomllib.load(f).get("libraries", {}).get("needed", [])
    words = list(needed)
    if LIBC not in words:
        for soname in needed:
            path = os.path.join(libdir, soname)
            if not os.path.isfile(path):
                continue
            with open(path, "rb") as f:
                dylink = parse_wasm(f.read()).get("dylink") or {}
            if LIBC in dylink.get("needed", []):
                words.append(LIBC)
                break
    print(" ".join(words))
    return 0


if __name__ == "__main__":
    sys.exit(main())
