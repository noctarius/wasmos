#!/usr/bin/env python3
"""Populate a staged WASMOS SDK's sysroot headers, wrappers, libexec and share/.

The archives (libc.a, crt1.o, ...) are built by the build system into
<sdk>/sysroot/lib/<triple>; this script stages everything else and writes
<sdk>/wasmos-sdk.conf, which the wrappers source.

Header rewrite: several public headers include the generated ABI headers by a
repo-relative path (../../../../abi/generated/c/...), at more than one depth.
No sysroot can reproduce that layout, so every staged header has those includes
rewritten to <wasmos/abi/...>, and the rewrite is asserted: a silent miss would
produce a sysroot that cannot compile anything that talks to a service.
"""

from __future__ import annotations

import argparse
import os
import re
import shutil
import stat
import sys
from pathlib import Path

ABI_INCLUDE = re.compile(r"(\.\./)+abi/generated/c/")
WRAPPERS = [
    "wasmos-clang",
    "wasmos-clang++",
    "wasmos-zig",
    "wasmos-asc",
    "wasmos-rustc",
    "wasmos-tinygo",
    "wasmos-pack",
    "wasmos-inspect",
]
EXEC_MODE = stat.S_IRUSR | stat.S_IWUSR | stat.S_IXUSR | stat.S_IRGRP | stat.S_IXGRP
CONF_KEYS = [
    "VERSION",
    "TARGET",
    "TARGET_LLVM",
    "CLANG",
    "CLANGXX",
    "ZIG",
    "ZIG_STACK_SIZE",
    "ZIG_VA_LIMIT",
    "CHAN_MEMORY_ALLOWANCE",
    "ASC",
    "RUSTC",
    "TINYGO",
    "WASMOPT",
]


def copy(src: Path, dst_dir: Path, mode: int | None = None, overwrite: bool = True):
    dst_dir.mkdir(parents=True, exist_ok=True)
    dst = dst_dir / src.name
    if not overwrite and dst.exists():
        return
    shutil.copyfile(src, dst)
    if mode is not None:
        os.chmod(dst, mode)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--src", type=Path, required=True)
    ap.add_argument("--sdk", type=Path, required=True)
    ap.add_argument("--packer", type=Path)
    ap.add_argument("--as-source", type=Path, action="append", default=[])
    ap.add_argument(
        "--tool",
        action="append",
        default=[],
        metavar="NAME=PATH",
        help="binutils face: wasmos-NAME execs PATH",
    )
    ap.add_argument("--conf", action="append", default=[], metavar="KEY=VALUE")
    ap.add_argument(
        "--include-dir",
        type=Path,
        action="append",
        default=[],
        help="a switched-on library's headers: DIR/*.h and DIR/wasmos/*.h",
    )
    ap.add_argument(
        "--include-file",
        type=Path,
        action="append",
        default=[],
        help="a switched-on library's single header, staged at the sysroot's top level",
    )
    ap.add_argument(
        "--include-subdir",
        type=Path,
        action="append",
        default=[],
        help="a switched-on library's header directory: DIR/*.h staged as <NAME/*.h>, "
        "NAME being DIR's name",
    )
    ap.add_argument(
        "--library",
        action="append",
        default=[],
        metavar="NAME",
        help="a switched-on library whose language bindings are staged",
    )
    ap.add_argument(
        "--library-off",
        action="append",
        default=[],
        metavar="NAME",
        help="a switched-off library whose archive and link stub are removed",
    )
    ap.add_argument("--stamp", type=Path, required=True)
    args = ap.parse_args()

    src, sdk = args.src, args.sdk
    libc = src / "src/libc"
    libsys = src / "src/libsys/wasm"
    drivers = src / "src/drivers/include"
    inc = sdk / "sysroot/include"

    # --- headers -------------------------------------------------------------
    # Restaged whole, so a switched-off library leaves no header behind.
    shutil.rmtree(inc, ignore_errors=True)
    for h in libc.glob("include/*.h"):
        copy(h, inc)
    for h in libc.glob("include/sys/*.h"):
        copy(h, inc / "sys")
    # Staged in the in-tree include-search order (libui, libc, libsys), first
    # copy wins, so a sysroot build resolves <wasmos/x.h> to the same file an
    # in-tree build does.
    # TODO: libc and libsys each carry their own diverged wasmos/mutex.h and
    # wasmos/rtc_ipc.h; the sysroot ships libc's and drops libsys's copy, so an
    # SDK app and a libsys object can see different declarations of one header.
    wasmos_inc = inc / "wasmos"
    for d in (
        src / "src/libui/include/wasmos",
        src / "src/libcbor/include/wasmos",
        src / "src/libvg/include/wasmos",
        src / "src/libtls/include/wasmos",
        *(d / "wasmos" for d in args.include_dir),
        libc / "include/wasmos",
        libsys / "include/wasmos",
    ):
        for h in sorted(d.glob("*.h")):
            copy(h, wasmos_inc, overwrite=False)
    # A switched-on library's own top-level headers: a directory's (libz's
    # generated zlib.h) or one by one (zstd.h of zstd's lib/, beside headers
    # of parts the library does not build).
    for d in args.include_dir:
        for h in sorted(d.glob("*.h")):
            copy(h, inc)
    for h in args.include_file:
        copy(h, inc)
    # A switched-on library's headers that its top-level header includes from
    # a directory of their own (lzma.h's "lzma/base.h", ...).
    for d in args.include_subdir:
        for h in sorted(d.glob("*.h")):
            copy(h, inc / d.name)
    # src/drivers/include holds the headers wasmos/{ipc,proc,net}.h and libsys.h
    # include by bare name; they are part of the public surface.
    for h in drivers.glob("*.h"):
        copy(h, inc)
    for h in drivers.glob("wasmos/*.h"):
        copy(h, inc / "wasmos")
    for h in (src / "abi/generated/c").glob("*.h"):
        copy(h, inc / "wasmos/abi")
    # Monocypher's headers, for apps linking -lmonocypher.
    copy(src / "libs/monocypher/src/monocypher.h", inc)
    copy(src / "libs/monocypher/src/optional/monocypher-ed25519.h", inc)
    # TinyCBOR's public headers, for the package reader (wasmos/wap_meta.h, in
    # libcbor) and apps linking -ltinycbor, with the two its CMake would
    # generate (src/shared/tinycbor).
    copy(src / "libs/tinycbor/src/cbor.h", inc)
    copy(src / "src/shared/tinycbor/tinycbor-export.h", inc)
    copy(src / "src/shared/tinycbor/tinycbor-version.h", inc)
    # nanosvg's parser and rasterizer declarations, for wasmos/libui_svg.h and
    # apps linking -lnanosvg.
    copy(src / "libs/nanosvg/src/nanosvg.h", inc)
    copy(src / "libs/nanosvg/src/nanosvgrast.h", inc)
    # The TinyVG decoder and encoder, for wasmos/libui_svg.h and apps linking
    # -ltinyvg.
    copy(src / "src/shared/tinyvg/tinyvg.h", inc)

    for h in inc.rglob("*.h"):
        text = h.read_text()
        rewritten = ABI_INCLUDE.sub("wasmos/abi/", text)
        if rewritten != text:
            h.write_text(rewritten)
    for h in inc.rglob("*.h"):
        if ABI_INCLUDE.search(h.read_text()):
            sys.exit(f"sdk_stage: {h} still carries a repo-relative ABI include")
    if not (inc / "wasmos/abi/wasmos_imports.h").exists():
        sys.exit("sdk_stage: generated ABI headers missing from the sysroot")

    # --- host tools the wrappers front ---------------------------------------
    libexec = sdk / "libexec/wasmos"
    if args.packer and args.packer.exists():
        copy(args.packer, libexec, EXEC_MODE)
    copy(src / "scripts/wasm_inspect.py", libexec)
    copy(src / "scripts/wasm_stack_check.py", libexec)
    copy(src / "scripts/sdk_needed.py", libexec)

    # --- driver + tool wrappers ----------------------------------------------
    for w in WRAPPERS:
        copy(src / "scripts/sdk" / w, sdk / "bin", EXEC_MODE)
    for spec in args.tool:
        name, _, tool = spec.partition("=")
        if not tool or not Path(tool).exists():
            continue
        path = sdk / "bin" / f"wasmos-{name}"
        path.write_text(
            f"#!/bin/sh\n# wasmos-{name} - the SDK's {tool} face. "
            f'Generated by scripts/sdk_stage.py.\nexec "{tool}" "$@"\n'
        )
        os.chmod(path, EXEC_MODE)

    # --- share/ --------------------------------------------------------------
    # Restaged whole, so a switched-off library leaves no binding behind.
    share = sdk / "share/wasmos"
    shutil.rmtree(share, ignore_errors=True)
    for z in (
        "wasmos.zig",
        "coroutine.zig",
        "chan.zig",
        "wasmos_io.zig",
        "libcbor.zig",
        "libvg.zig",
        "libtls.zig",
        "libterm.zig",
    ):
        copy(libc / "zig" / z, share / "zig")
    # wasmos.zig imports the generated error vocabulary by bare name.
    copy(src / "abi/generated/zig/wasmos_status.zig", share / "zig")
    for h in libc.glob("zig/compat/*.h"):
        copy(h, share / "zig/compat")
    copy(libc / "assemblyscript/runtime.ts", share / "assemblyscript")
    for t in ("dylink.ts", "libcbor.ts", "libvg.ts", "libtls.ts"):
        copy(libc / "assemblyscript/library" / t, share / "assemblyscript/library")
    for a in args.as_source:
        copy(a, share / "assemblyscript")
    if (src / "tools/as_coroutine_transform.mjs").exists():
        copy(src / "tools/as_coroutine_transform.mjs", libexec)
    for r in ("wasmos.rs", "coroutine.rs", "libcbor.rs", "libvg.rs", "libtls.rs"):
        copy(libc / "rust" / r, share / "rust")
    for g in ("wasmos.go", "coroutine.go", "heap.go"):
        copy(libc / "go" / g, share / "go")
    # The allocator a Go main module that loads shared libraries exports, and
    # the bindings of libcbor.wlp, libvg.wlp and libtls.wlp (wasmos-tinygo
    # stages them only then).
    for g in ("app_heap.go", "libcbor.go", "libvg.go", "libtls.go"):
        copy(libc / "go/library" / g, share / "go/library")
    # The bindings of the switched-on libraries (scripts/sdk/BUILD.py,
    # SWITCHED_LIBRARIES), beside the others for Zig, Go and AssemblyScript;
    # the Rust one is a sibling module of the app (`mod libz;`), which
    # wasmos-rustc stages from rust/libraries.
    for name in args.library:
        copy(libc / "zig" / f"{name}.zig", share / "zig")
        copy(libc / "rust" / f"{name}.rs", share / "rust/libraries")
        copy(libc / "go/library" / f"{name}.go", share / "go/library")
        copy(
            libc / "assemblyscript/library" / f"{name}.ts",
            share / "assemblyscript/library",
        )
    # wasmos.go uses the generated error constants; a Go guest compiles flat.
    copy(src / "abi/generated/go/wasmos_status.go", share / "go")
    for c in (
        "ipc_future_wasm.c",
        "go_coroutine_trampoline.c",
        "service_runtime_wasm.c",
        "go_async_app_wasm.c",
        "chan_wasm.c",
        "chan_loop_wasm.c",
        "fs_wasm.c",
        "go_c_heap.c",
    ):
        copy(libsys / c, share / "go/c")
    # The channel client's core, shared with native libsys.
    copy(src / "src/libsys/common/chan.c", share / "go/c")
    # The WASM coroutine runtime: its file, the shared core and the internal
    # headers they include from their own directory.
    for c in (
        "coroutines_wasm.c",
        "coroutines_core.c",
        "coroutines_wasm.h",
        "coroutines_core.h",
    ):
        copy(src / "src/shared/coroutines" / c, share / "go/c")
    # The event loop and the transport header it includes from its own
    # directory.
    for c in ("event_loop.c", "transport_wasm.h"):
        copy(src / "src/shared/libsys" / c, share / "go/c")
    copy(src / "scripts/sdk/default-manifest.toml", share)
    copy(src / "scripts/sdk/WASMOSToolchain.cmake", sdk / "share/cmake/WASMOS")
    copy(src / "scripts/sdk/Platform/WASMOS.cmake", sdk / "share/cmake/WASMOS/Platform")

    # --- wasmos-sdk.conf -----------------------------------------------------
    conf = dict(c.partition("=")[::2] for c in args.conf)
    # A switched-off library's archive and link stub, left by an earlier
    # build, so -l<name> no longer finds them.
    libdir = sdk / "sysroot/lib" / conf.get("TARGET", "")
    for name in args.library_off:
        for ext in ("a", "wlp"):
            (libdir / f"{name}.{ext}").unlink(missing_ok=True)
    lines = ["# Generated by scripts/sdk_stage.py - do not edit."]
    lines += [f"WASMOS_SDK_{k}={conf.get(k, '')}" for k in CONF_KEYS]
    (sdk / "wasmos-sdk.conf").write_text("\n".join(lines) + "\n")

    args.stamp.parent.mkdir(parents=True, exist_ok=True)
    args.stamp.write_text("staged\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
