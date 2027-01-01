"""WASMOS-specific build helpers shared by manifests: guest modules, native
ring-3 modules, packing, ESP installation and kernel blobs.

buildgen.py is project-agnostic; anything that knows about the SDK drivers,
the packer, WARP AOT or the ESP layout lives here.
"""

from __future__ import annotations

import tomllib
import os
import shlex
import subprocess
import sys
from pathlib import Path

from toolchains import CARGO_CRATES, RUST_LIBRARY_TOOLCHAIN, arch

# SDK drivers by source language. Every one accepts
# `--emit-wasm --wasmos-manifest=<m> <sources> -o <x>.wasm`.
DRIVERS = {
    "c": "wasmos-clang",
    "zig": "wasmos-zig",
    "as": "wasmos-asc",
    "rust": "wasmos-rustc",
    "go": "wasmos-tinygo",
}


# Kconfig switch and required tools per guest language other than C. Zig and
# AssemblyScript carry core components, so Kconfig keeps their switches on
# (WASMOS_CORE_LANGUAGES) and a missing tool is a configure error. Modules
# wasmos-rustc and wasmos-tinygo build are examples: without the switch or the
# tool they are not built, and install() reports their packages as switched
# off. The Cargo-built Rust libraries are not gated here: a missing piece of
# their toolchain fails the build (cargo_wasm_module).
LANG_GATES = {
    "zig": ("ZIG_ENABLE", ["zig"]),
    "as": ("AS_ENABLE", ["asc"]),
    "rust": ("RUST_ENABLE", ["rustc"]),
    "go": ("GO_ENABLE", ["tinygo", "wasm-opt"]),
}
REQUIRED_LANGS = {"zig", "as"}


def lang_available(b, lang: str) -> bool:
    gate = LANG_GATES.get(lang)
    if gate is None:
        return True
    symbol, tools = gate
    missing = [t for t in tools if not b.tools.get(t)]
    if lang in REQUIRED_LANGS and missing:
        raise SystemExit(
            f"buildgen: {b.dir}/BUILD.py needs {', '.join(missing)}: core "
            f"components are written in {lang} (configure finds the tools)"
        )
    return bool(b.cfg.get(symbol, True)) and not missing


def _run(tool: str) -> str:
    """argv[0] spelling of a tool built into the build directory: a bare name
    would be looked up on PATH."""
    return tool if "/" in tool else f"./{tool}"


def _manifest_aot(manifest: Path):
    """The manifest's [package] `aot` setting: "all" for `aot = "all"`, True for
    `aot = true`, False when it is false or absent. Any other value, and an
    `aot` key outside [package], stops the generation rather than quietly
    packing no AOT code."""
    try:
        data = tomllib.loads(Path(manifest).read_text())
    except OSError:
        return False
    if "aot" in data:
        raise SystemExit(f"{manifest}: aot belongs in the [package] table")
    value = data.get("package", {}).get("aot", False)
    if value is True or value is False or value == "all":
        return value
    raise SystemExit(
        f'{manifest}: [package] aot must be true, false or "all", not {value!r}'
    )


def _manifest_needs_libraries(manifest: Path) -> bool:
    """Whether the manifest's [libraries] table names libraries the module needs:
    the packer writes them into the module's dylink.0 section after AOT, so the
    AOT build of such a module is told it is a link-set member
    (warp_aot --link-set-member; docs/architecture/41-dynamic-libraries.md)."""
    try:
        data = tomllib.loads(Path(manifest).read_text())
    except OSError:
        return False
    return bool(data.get("libraries", {}).get("needed"))


def _manifest_icons(manifest: Path) -> list[Path]:
    """The icon files the manifest's [app] table and its launchers name,
    resolved against the manifest's directory: the packer reads each into the
    package, so each is an input of its .wap. Validation is the packer's."""
    try:
        app = tomllib.loads(Path(manifest).read_text()).get("app", {})
    except OSError:
        return []
    names = [app.get("icon")] + [entry.get("icon") for entry in app.get("launcher", [])]
    base = Path(manifest).parent
    return sorted({base / n for n in names if isinstance(n, str)})


# Capability kinds a publisher's key may grant (capability_kind_for_apps in
# src/kernel/capability.c); ipc.basic is everyone's.
APP_KINDS = {"ipc.basic", "dma.buffer"}


def _initfs_packages(b):
    """The package files the tree's initfs image carries
    (scripts/initfs.<arch>.toml): started before the keyring exists."""
    toml = b.root / f"scripts/initfs.{arch(b.cfg).name}.toml"
    b.regen_on(toml)
    try:
        entries = tomllib.loads(toml.read_text())
    except OSError:
        return set()
    return {
        e.get("source", "")
        for table in entries.values()
        if isinstance(table, list)
        for e in table
        if isinstance(e, dict)
    }


def _signing_seed(b, name, manifest: Path):
    """The seed a package is signed with: the build's app key for an examples/
    package whose manifest asks only for app kinds (APP_KINDS) and that the
    initfs image does not carry, the system key for everything else. The kernel
    trusts the app key only once the keyring has registered it, and grants it the
    app kinds only, so a demo app that needs a critical kind -- system.control,
    mmio.map -- or that boot starts before the keyring is signed with the system
    key like the system's own packages (docs/architecture/10, "Signed
    Packages")."""
    try:
        examples = Path(manifest).resolve().is_relative_to(b.root / "examples")
        caps = tomllib.loads(Path(manifest).read_text()).get("capabilities", [])
    except OSError:
        return b.exports["signing.seed"]
    if (
        examples
        and all(c.get("name") in APP_KINDS for c in caps)
        and f"{name}.wap" not in _initfs_packages(b)
    ):
        return b.exports["signing.app_seed"]
    return b.exports["signing.seed"]


def _aot_cpu_features(b, arch):
    """The warp_aot --cpu-features list the tree compiles `arch`'s AOT binaries
    for: "lse" for aarch64 under WASMOS_WARP_AOT_ARM64_LSE, else none -- the
    architecture's baseline, which every supported CPU runs (docs/architecture/
    13-runtime-and-packaging.md, "AOT Binaries")."""
    if arch == "aarch64" and b.cfg.WASMOS_WARP_AOT_ARM64_LSE:
        return "lse"
    return None


def pack(
    b,
    name,
    image,
    manifest,
    aot=None,
    sign=True,
    hostcall_abi=None,
    ext="wap",
    native=None,
    native_abi=None,
    aot_cpu_features=None,
):
    """Pack a module image (.wasm or native .elf) into <name>.<ext>: .wap, or
    .wlp for a library package (docs/architecture/41-dynamic-libraries.md).

    Under WARP, a wasm module whose manifest says `aot = true` is compiled
    ahead of time for the tree's architecture and the .warpbin is bundled next
    to the bytecode, tagged with that architecture. `aot = "all"` bundles one per
    architecture (a "fat" package that runs from AOT code on either); system
    modules ship with the kernel that runs them and need only their own.
    `aot="foreign"` bundles every architecture EXCEPT the tree's: a test fixture
    for a package this kernel has no AOT binary for.
    `aot=False` forces the plain path (native images are never AOT-compiled).
    The package is signed with one of the build's keys (_signing_seed) when
    `sign` is True, unsigned when it is False, or with the key `sign` names when
    it is a path (str or PathLike) -- an Ed25519 seed file, or an RSA private key
    when it ends in ".pem": a test of the signature policy, or the system key
    for a ring-0 native image (native()). Any other value stops the generation
    rather than signing with a build key.
    `hostcall_abi` (an int) makes the AOT records name another host-call table
    than the tree's: a test fixture for a binary the kernel must not run.
    `aot_cpu_features` maps an architecture to the optional CPU features its
    AOT binary may use (warp_aot --cpu-features, e.g. "lse"); an architecture
    it does not name gets the tree's choice (_aot_cpu_features). The record
    then requires what the code uses, and a kernel whose CPUs lack it compiles
    the module at load.
    `native` maps an architecture to the native payload a native-backed
    library carries for it (native_payload()).
    `native_abi` stamps the header's native_abi: "ring3" for an image built
    against the libsys_native start file (native(ring3=True)), or an int, a
    test fixture for an image built against a table the kernel does not
    have."""
    sdk = b.exports["sdk"]
    manifest = Path(manifest)
    b.regen_on(manifest)  # `aot = true` is read at generation time
    wap = f"{name}.{ext}"
    argv = [_run(sdk["packer"]), "--manifest", manifest, "--in", image]
    implicit = [manifest, sdk["packer"], *_manifest_icons(manifest)]
    if aot is None:
        aot = _manifest_aot(manifest)
    warp_aot = b.exports.get("warp_aot")
    if aot and warp_aot:
        tools = warp_aot["tools"]
        member = _manifest_needs_libraries(manifest)
        cached = b.root / "scripts/warp_aot_cached.py"
        if aot == "all":
            arches = sorted(tools)
        elif aot == "foreign":
            arches = sorted(a for a in tools if a != warp_aot["tree"])
        else:
            arches = [warp_aot["tree"]]
        for arch in arches:
            warpbin = f"{name}.{arch}.warpbin"
            features = (aot_cpu_features or {}).get(arch, _aot_cpu_features(b, arch))
            # warp_aot runs through the content-addressed cache
            # (scripts/warp_aot_cached.py, docs/BUILD_SYSTEM.md Section 8): the
            # edge's inputs are unchanged, and a clean build directory copies
            # the outputs of an unchanged module instead of compiling it.
            b.command(
                [warpbin, f"{warpbin}.abi"],
                [
                    b.tools["python"],
                    cached,
                    _run(tools[arch]),
                    *(["--link-set-member"] if member else []),
                    *(["--cpu-features", features] if features else []),
                    image,
                    warpbin,
                ],
                inputs=[image],
                implicit=[tools[arch], cached],
                description=f"AOT {warpbin}",
            )
            argv += ["--compiled", f"{arch}={warpbin}"]
            implicit += [warpbin, f"{warpbin}.abi"]
        if hostcall_abi is not None:
            argv += ["--hostcall-abi", f"0x{hostcall_abi:08X}"]
    if native_abi is not None:
        argv += [
            "--native-abi",
            native_abi if isinstance(native_abi, str) else f"0x{native_abi:08X}",
        ]
    for native_arch, elf in sorted((native or {}).items()):
        argv += ["--native", f"{native_arch}={elf}"]
        implicit.append(elf)
    # The kernel grants a privileged capability only to a package signed with
    # the build's key (docs/architecture/10-capability-and-policy.md).
    if sign is True:
        seed = _signing_seed(b, name, manifest)
    elif sign is False:
        seed = None
    elif isinstance(sign, (str, os.PathLike)):
        seed = Path(sign)
    else:
        raise TypeError(
            f"pack({name}): sign must be True, False or a key path, not {sign!r}"
        )
    if seed is not None:
        argv += ["--sign-rsa" if seed.suffix == ".pem" else "--sign", seed]
        implicit.append(seed)
    argv += ["--out", wap]
    b.command([wap], argv, inputs=[image], implicit=implicit, description=f"PACK {wap}")
    b.alias("modules", wap)
    return wap


def guest(
    b,
    name,
    sources,
    manifest=None,
    lang="c",
    flags=(),
    wasm=None,
    aot=None,
    cxx=False,
    libs=(),
    embeds=(),
    shared=False,
    pie=False,
    native=None,
    aot_cpu_features=None,
):
    """Build a guest module with the staged SDK and pack it into <name>.wap.

    `manifest` defaults to linker.metadata beside the manifest file; its
    [link] section sizes the module, so it is an input. C sources compile one
    object each with an exact header depfile and link in source order (the
    order is part of the image); other languages are a single driver call
    whose inputs are the listed sources. `libs` are link inputs (e.g.
    "-lmonocypher" for an SDK library), placed after the objects or sources.
    The C and Zig drivers honour -l<name>; the Rust, Go and AssemblyScript
    drivers do not take link inputs. `embeds` are generated files the C
    sources #embed: each object waits for them, as its depfile cannot name a
    file before it exists, and so does `lint` (exports "lint.inputs"), whose
    compile of the same sources needs them too.
    Returns the .wap path, or None when the language is disabled or its
    toolchain is missing.

    `shared=True` builds a library instead (C only, docs/architecture/
    41-dynamic-libraries.md): position-independent objects linked -shared into
    dylib/<name>.wlp, the module itself, and packed into <name>.wlp. A module
    linking against a library names the module file among its link inputs
    (`libs`), and wasm-ld records that file's name, <name>.wlp, in its NEEDED
    list; returns the package path, and `library_stub(name)` the module's.
    `native` (pack()) makes the library native-backed: the module is its
    facade.

    `pie=True` builds a position-independent main module (C only) that takes
    the C library and the service runtime from libc.wlp (wasmos-clang -pie)."""
    if not lang_available(b, lang):
        return None
    if shared and lang != "c":
        raise SystemExit(f"guest({name}): shared libraries are built from C only")
    if pie and lang != "c":
        raise SystemExit(
            f"guest({name}): position-independent mains are built from C only"
        )
    sdk = b.exports["sdk"]
    manifest = Path(manifest) if manifest else b.src("linker.metadata")
    sources = [Path(s) for s in sources]
    wasm = wasm or (library_stub(name) if shared else f"{name}.wasm")
    driver = f"{sdk['bin']}/{DRIVERS[lang]}"
    head = [driver]
    if cxx:
        head.append("--wasmos-cxx")
    deps = [manifest, *sdk["deps"]]

    if lang == "c":
        b.exports.setdefault("lint.inputs", []).extend(embeds)
        cflags = [f"-DWASMOS_TRACE={b.cfg.flag('WASMOS_TRACE')}", *flags]
        if shared or pie:
            cflags.append("-fPIC")
        # The driver runs its compiler through $WASMOS_CC_LAUNCHER, set
        # beside the launcher's own environment (`env NAME=VALUE ...`).
        compile_head = head
        if b.launcher:
            *settings, ccache = b.launcher
            compile_head = [*settings, f"WASMOS_CC_LAUNCHER={ccache}", *head]
        objs = []
        for src in sources:
            obj = b.obj_path(src, subdir=f"obj/guest/{name}")
            b.command(
                [obj],
                compile_head
                + cflags
                + ["-MD", "-MF", f"{obj}.d", "-c", src, "-o", obj],
                inputs=[src],
                implicit=[*sdk["deps"], *embeds],
                depfile=f"{obj}.d",
                description=f"CC[guest] {obj}",
            )
            objs.append(obj)
            # The driver is a wrapper over the staged sysroot. Index the same
            # compile against the in-tree headers the sysroot is staged from, so
            # tools resolve (and diagnose) the real files without a staged SDK.
            wasm32 = b.toolchain("wasm32").tc
            b.index(src, [wasm32.cxx if cxx else wasm32.cc, *wasm32.cflags, *cflags])
        b.command(
            [wasm],
            head
            + (["-shared"] if shared else [])
            + (["-pie"] if pie else [])
            + [
                "--emit-wasm",
                f"--wasmos-manifest={manifest}",
                *objs,
                *libs,
                "-o",
                wasm,
            ],
            inputs=objs,
            implicit=deps + [lib for lib in libs if str(lib).endswith(".wlp")],
            description=f"LINK[guest] {wasm}",
        )
    else:
        # C sources a Zig/Rust/Go driver compiles internally, indexed against
        # the in-tree headers.
        wasm32 = b.toolchain("wasm32").tc
        for src in sources:
            if src.suffix == ".c":
                b.index(src, [wasm32.cc, *wasm32.cflags, *flags])
        b.command(
            [wasm],
            head
            + [
                "--emit-wasm",
                f"--wasmos-manifest={manifest}",
                *flags,
                *sources,
                *libs,
                "-o",
                wasm,
            ],
            inputs=sources,
            implicit=deps,
            description=f"WASM[{lang}] {wasm}",
        )
    return pack(
        b,
        name,
        wasm,
        manifest,
        aot=aot,
        ext="wlp" if shared else "wap",
        native=native,
        aot_cpu_features=aot_cpu_features,
    )


# A native payload (src/drivers/include/wasmos_native_lib.h): position-
# independent freestanding code with nothing exported but what a source marks,
# and no floating-point or vector register use. TODO(#821): the kernel
# preserves those of ring-3 code across every kernel entry (docs/architecture/
# 08, "FP/SIMD state"); the flag stays until the native-backed libraries are
# checked without it.
NATIVE_PAYLOAD_CFLAGS = [
    "-std=c11",
    "-O2",
    "-ffreestanding",
    "-fno-builtin",
    "-fPIC",
    "-fvisibility=hidden",
    "-fno-stack-protector",
    "-fno-strict-aliasing",
    "-mgeneral-regs-only",
    "-Wall",
    "-Wextra",
    "-Werror",
]
# A shared object linked at 0 whose only dynamic relocations are relative
# ones, with a SysV hash table and each segment on pages of its own.
NATIVE_PAYLOAD_LDFLAGS = [
    "-shared",
    "-Bsymbolic",
    "--no-undefined",
    "-z",
    "text",
    "-z",
    "max-page-size=4096",
    "-z",
    "separate-loadable-segments",
    "--hash-style=sysv",
    "--build-id=none",
    "--strip-debug",
]


def native_payload(b, name, sources, flags=(), objs=()):
    """Build the native payload of native-backed library `name` for the tree's
    architecture: `sources` (the library's native code and its generated
    <library>_native.c, scripts/gen_native_lib.py) with the bridge runtime
    (src/libnbridge/native) and libc's memory functions (src/libc/src/mem.c),
    linked into native/<name>.<arch>.so. `objs` are
    objects the library compiled itself, such as vendored code built with
    other warnings than NATIVE_PAYLOAD_CFLAGS allow, compiled with those flags
    otherwise. Returns the {arch: path} mapping pack(native=...) takes."""
    target = arch(b.cfg)
    native = b.toolchain("native")
    runtime = b.root / "src/libnbridge/native"
    includes = [
        f"-I{b.root / 'src/libnbridge/include'}",
        f"-I{b.root / 'src/drivers/include'}",
        f"-I{b.root / 'abi/generated/c'}",
    ]
    objs = list(objs) + native.compile(
        [
            *sources,
            runtime / "nbridge.c",
            runtime / "nbridge_heap.c",
            runtime / f"nbridge_switch_{target.name}.S",
        ],
        cflags=[*NATIVE_PAYLOAD_CFLAGS, *includes, *flags],
        subdir=f"obj/native-payload/{name}",
    )
    objs += native.compile(
        [b.root / "src/libc/src/mem.c"],
        cflags=[*NATIVE_PAYLOAD_CFLAGS, "-iquote", str(b.root / "src/libc/include")],
        subdir=f"obj/native-payload/{name}",
    )
    elf = native.link(
        f"native/{name}.{target.name}.so", objs, flags=NATIVE_PAYLOAD_LDFLAGS
    )
    return {target.name: elf}


# The linker flags of a library (docs/architecture/41-dynamic-libraries.md,
# "ABI"): position-independent, no entry, constructors exported for the
# loader, imports left to the link set. The flags src/libvg/BUILD.py links the
# system libraries with.
LIBRARY_LDFLAGS = [
    "-shared",
    "--experimental-pic",
    "--no-entry",
    "--export-if-defined=__wasm_call_ctors",
    "--unresolved-symbols=import-dynamic",
    "--strip-debug",
]

# rustc flags of a Rust library's crates and of the core, alloc and
# compiler_builtins it rebuilds: position-independent code (rustup's
# prebuilt wasm32 core is not), and hidden default visibility, so a symbol
# the crate does not export with #[no_mangle] is neither exported from the
# library nor reached through a GOT entry.
RUST_LIBRARY_RUSTFLAGS = "-C relocation-model=pic -Zdefault-visibility=hidden"

_cargo_warned = set()


def _refuse(b, outputs, message, description):
    """An edge that fails, printing `message`, for `outputs`: a piece of the
    toolchain is missing, so the build stops at whatever needs them instead of
    leaving them out. The generator prints the message as a warning once,
    unless the edge belongs to a switched-off component."""
    if message not in _cargo_warned and not b.switched_off:
        _cargo_warned.add(message)
        print(f"buildgen: warning: {message}", file=sys.stderr)
    b.command(
        outputs,
        ["sh", "-c", f"echo {shlex.quote('error: ' + message)} >&2; exit 1"],
        description=description,
    )


def cargo_problem(b):
    """Why this tree cannot build or lint the Cargo crates, or None: cargo
    and rustc of RUST_LIBRARY_TOOLCHAIN (toolchains.py) with the rust-src
    component."""
    release = RUST_LIBRARY_TOOLCHAIN
    if "cargo-vendor-cache" not in b.tools:
        return (
            f"{b.out} was configured before the Rust library toolchain and "
            f"its vendor cache were set up; re-run ./configure {b.out}"
        )
    install = (
        f"rustup toolchain install {release} --profile minimal "
        "--component rust-src,clippy,rustfmt --target wasm32-unknown-unknown"
    )
    cargo = b.tools.get("cargo")
    if not cargo:
        return (
            f"the Rust libraries (libvector.wlp, rust_wlp) need Rust {release} "
            f"(RUST_LIBRARY_TOOLCHAIN in scripts/buildgen/toolchains.py) and "
            f"none was found: {install}, then re-run ./configure {b.out}, or "
            f"pass --cargo=<its cargo>; without Rust, configure with "
            f"--set RUST_ENABLE=n"
        )
    try:
        sysroot = subprocess.run(
            [str(Path(cargo).parent / "rustc"), "--print", "sysroot"],
            capture_output=True,
            text=True,
            check=True,
        ).stdout.strip()
    except (OSError, subprocess.CalledProcessError):
        return f"{cargo}: the rustc beside it does not run; {install}"
    if not (Path(sysroot) / "lib/rustlib/src/rust/library/Cargo.lock").is_file():
        return (
            f"Rust {release} at {sysroot} has no rust-src component, which "
            f"-Zbuild-std rebuilds core and alloc from: rustup component add "
            f"rust-src --toolchain {release}"
        )
    return None


def cargo_vendor_link(b) -> Path:
    """The build directory's link to the vendor set its Cargo crates read
    crates.io from (scripts/fetch_cargo_vendor.py --link)."""
    return Path(b.out) / "cargo/vendor"


def cargo_vendor(b):
    """The stamp of the vendor set every Cargo crate reads crates.io from
    (scripts/fetch_cargo_vendor.py: a set in the b.tools "cargo-vendor-cache"
    directory, which cargo_vendor_link names), and the `cargo-vendor` target
    that fills it.
    The step runs on every build: it depends on `cargo-vendor-check`, a phony
    without inputs that ninja always considers out of date, so a set removed
    under a current stamp is vendored again; restat keeps the cargo edges
    behind it from rebuilding while the stamp is unchanged. Defined once per
    graph."""
    stamp = b.exports.get("cargo.vendor")
    if stamp:
        return stamp
    stamp = "cargo/vendor.stamp"
    problem = cargo_problem(b)
    if problem:
        _refuse(b, [stamp], problem, "CARGO-VENDOR")
    else:
        script = b.root / "scripts/fetch_cargo_vendor.py"
        crates = [b.root / c for c in CARGO_CRATES]
        b.alias("cargo-vendor-check")
        b.command(
            [stamp],
            [
                b.tools["python"],
                script,
                "--cargo",
                b.tools["cargo"],
                "--cache",
                b.tools["cargo-vendor-cache"],
                "--link",
                cargo_vendor_link(b),
                "--stamp",
                stamp,
                *crates,
            ],
            implicit=[
                script,
                "cargo-vendor-check",
                *(c / f for c in crates for f in ("Cargo.toml", "Cargo.lock")),
            ],
            restat=True,
            description="CARGO-VENDOR",
        )
    b.alias("cargo-vendor", stamp)
    b.exports["cargo.vendor"] = stamp
    return stamp


def _crate_inputs(b, crate: Path) -> list[Path]:
    """The files a build of the Cargo crate in `crate` reads: its manifest,
    lockfile and sources, the files outside src/ its manifest names
    ([package.metadata.wasmos] inputs), and those of the crates it names by
    path."""
    crate = Path(crate)
    with open(crate / "Cargo.toml", "rb") as f:
        manifest = tomllib.load(f)
    b.regen_on(crate / "Cargo.toml")
    files = [crate / "Cargo.toml", *b.glob("src/**/*.rs", crate)]
    extra = manifest.get("package", {}).get("metadata", {}).get("wasmos", {})
    files += [(crate / p).resolve() for p in extra.get("inputs", [])]
    if (crate / "Cargo.lock").is_file():
        files.append(crate / "Cargo.lock")
    for dep in manifest.get("dependencies", {}).values():
        if isinstance(dep, dict) and "path" in dep:
            files += _crate_inputs(b, (crate / dep["path"]).resolve())
    return files


def cargo_wasm_module(b, crate, output, libs=()):
    """Link the Cargo crate in directory `crate` -- a `staticlib` whose
    release profile has fat LTO and panic = "abort" -- into the library module
    `output` (docs/architecture/41-dynamic-libraries.md), NEEDING each library
    module in `libs` (e.g. b.exports "sdk.libc_wlp"). cargo of
    RUST_LIBRARY_TOOLCHAIN rebuilds core, alloc and compiler_builtins from its
    rust-src with the crate (-Zbuild-std; a stable release takes the unstable
    flag with RUSTC_BOOTSTRAP=1), offline and --locked, reading crates.io from
    the vendor directory only (cargo_vendor); wasm-ld links the whole archive
    -shared. A tree without that toolchain gets an edge that fails naming what
    is missing (cargo_problem), so the library is never left out quietly.
    Returns `output`."""
    problem = cargo_problem(b)
    if problem:
        _refuse(b, [output], problem, f"CARGO {output}")
        return output
    stamp = cargo_vendor(b)
    crate = Path(crate)
    with open(crate / "Cargo.toml", "rb") as f:
        crate_name = tomllib.load(f)["package"]["name"].replace("-", "_")
    cargo = b.tools["cargo"]
    target_dir = f"cargo/{Path(output).stem}"
    staticlib = f"{target_dir}/wasm32-unknown-unknown/release/lib{crate_name}.a"
    b.command(
        [staticlib],
        [
            "env",
            "RUSTC_BOOTSTRAP=1",
            f"RUSTC={Path(cargo).parent / 'rustc'}",
            f"RUSTFLAGS={RUST_LIBRARY_RUSTFLAGS}",
            cargo,
            "build",
            "--quiet",
            "--offline",
            "--locked",
            "--release",
            "--manifest-path",
            crate / "Cargo.toml",
            "--target",
            "wasm32-unknown-unknown",
            "-Zbuild-std=core,alloc,compiler_builtins",
            "--target-dir",
            target_dir,
            "--config",
            'source.crates-io.replace-with="wasmos-vendor"',
            "--config",
            f'source.wasmos-vendor.directory="{cargo_vendor_link(b)}"',
        ],
        inputs=_crate_inputs(b, crate),
        implicit=[stamp],
        restat=True,
        description=f"CARGO {staticlib}",
    )
    return b.toolchain("wasm32").link(
        output,
        [staticlib],
        flags=[*LIBRARY_LDFLAGS, "--whole-archive"],
        implicit=list(libs),
        libs=list(libs),
    )


def library_stub(name):
    """The module file of the library guest(name, shared=True) builds: the
    link input that makes a module NEED <name>.wlp."""
    return f"dylib/{name}.wlp"


def svg_to_tvg(b, svg, out):
    """Convert the SVG icon `svg` to the TinyVG document `out` (relative to
    the build directory) with the packer's --svg2tvg, for an icon a module
    compiles in. The build fails when the icon is not convertible. Returns
    `out`."""
    packer = b.exports["sdk"]["packer"]
    b.command(
        [out],
        [_run(packer), "--svg2tvg", svg, out],
        inputs=[svg],
        implicit=[packer],
        description=f"TVG {out}",
    )
    return out


# Where a ring-3 native image is linked: MM_USER_IMAGE_BASE
# (src/kernel/include/memory.h), the start of the user image window the
# ring-3 loader accepts segments in.
NATIVE_RING3_IMAGE_BASE = 0x8800000000

# Compile flags every object of a ring-3 native image needs. The image is
# linked above 4 GiB, which the small code model's absolute 32-bit relocations
# cannot reach on x86_64; position-independent code addresses everything
# PC-relative, and the static link resolves it to a fixed-address executable.
NATIVE_RING3_CFLAGS = ["-fPIE"]


def native(b, name, objs, entry, manifest=None, image_base=None, elf=None, ring3=False):
    """Link native objects into a static ELF and pack it into <name>.wap.
    Native images are never AOT-compiled. Returns the .wap path.

    `ring3` builds an image the kernel runs in user mode
    (docs/architecture/13-runtime-and-packaging.md, "Native Payloads"): the
    libsys_native start file (src/libsys/native/native_start.c) is linked
    first and is the ELF entry, `entry` is bound to its wasmos_native_entry,
    the image is linked at NATIVE_RING3_IMAGE_BASE, and the package is tagged
    with the system-call table it was built against (--native-abi ring3).
    `objs` must be compiled with NATIVE_RING3_CFLAGS. Without it the image is
    linked at its own addresses and run in ring 0 (#175), which the kernel
    allows only a package signed with the system key (#838), so the package is
    signed with it wherever it lives.
    TODO(#175): the kernel still has a ring-0 loader, so a ring-0 image must be
    signed with the system key until P6 removes that loader."""
    manifest = Path(manifest) if manifest else b.src("linker.metadata")
    elf = elf or f"{name}.elf"
    argv = [b.tools["ld.lld"]]
    if ring3:
        start = b.root / "src/libsys/native"
        objs = [
            *b.toolchain("native").compile(
                [
                    start / "native_start.c",
                    start / f"native_start_{arch(b.cfg).name}.S",
                ],
                flags=[
                    "-ffreestanding",
                    "-fno-builtin",
                    "-fno-stack-protector",
                    "-O2",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    *NATIVE_RING3_CFLAGS,
                    f"-I{b.root / 'src/drivers/include'}",
                    f"-I{b.root / 'abi/generated/c'}",
                    "-iquote",
                    str(b.root / "src/libc/include"),
                ],
                subdir=f"obj/native-start/{name}",
            ),
            *objs,
        ]
        image_base = image_base or f"0x{NATIVE_RING3_IMAGE_BASE:X}"
        argv += ["-e", "_wasmos_native_start", f"--defsym=wasmos_native_entry={entry}"]
    else:
        argv += ["-e", entry]
    if image_base:
        argv.append(f"--image-base={image_base}")
    argv += ["-static", *objs, "-o", elf]
    b.command([elf], argv, inputs=objs, description=f"LINK[native] {elf}")
    return pack(
        b,
        name,
        elf,
        manifest,
        aot=False,
        native_abi="ring3" if ring3 else None,
        sign=True if ring3 else b.exports["signing.seed"],
    )


def translate_c(b, out, header, includes, target, implicit=()):
    """Translate a C header into a Zig module with `zig translate-c`.

    This is the build-time form of what `@cImport` did inside the compiler
    (removed in Zig 0.17): declarations come from the real header, so a struct
    layout cannot drift from the C side. The output depends on `target` (type
    sizes, alignment), so a host test and a guest object each translate their
    own copy. Zig emits no depfile, so `implicit` lists the headers the
    translation reads beyond `header`."""
    argv = [b.tools["zig"], "translate-c", "-target", target]
    argv += [x for d in includes for x in ("-I", str(d))] + [str(header)]
    b.command(
        [out],
        argv,
        inputs=[header],
        implicit=implicit,
        description=f"TRANSLATE-C {out}",
        stdout=out,
    )
    return out


def native_libsys_modules(b, stem, target):
    """The `libsys` module of a native Zig service and the `libsys_c` module it
    imports (src/libsys/native/zig/c_abi.h translated for `target`), as entries
    for `zig_object`'s `modules`. `stem` names the translated file."""
    root = b.root
    libsys = root / "src/libsys/native"
    drivers_inc = root / "src/drivers/include"
    includes = [drivers_inc, libsys / "include"]
    c_zig = translate_c(
        b,
        f"{stem}_libsys_c.zig",
        libsys / "zig/c_abi.h",
        includes,
        target,
        implicit=[
            *b.glob("*.h", root=drivers_inc),
            *b.glob("include/wasmos/*.h", root=libsys),
            *b.glob("*.h", root=root / "abi/generated/c"),
        ],
    )
    return {
        "libsys": (libsys / "zig/libsys.zig", includes, ["libsys_c"]),
        "libsys_c": (c_zig, []),
    }


def zig_object(b, out, root, includes, modules, implicit=(), root_deps=None, pie=False):
    """Compile a native Zig root module to an object for the target architecture.

    `includes` are the root module's -I directories. `modules` maps each
    dependency module name to (root file, its -I directories) or (root file, its
    -I directories, the modules it imports); each is defined with
    `-M<name>=<file>` after its own includes and `--dep` flags. The root module
    imports `root_deps`, by default every module. Zig emits no depfile, so
    `implicit` lists the files the object depends on beyond the module roots.
    `pie` compiles position-independent code, Zig's form of
    NATIVE_RING3_CFLAGS, for an object of a native(ring3=True) image."""
    argv = [
        b.tools["zig"],
        "build-obj",
        "-target",
        arch(b.cfg).zig_target,
        "-O",
        "ReleaseSmall",
        "-fstrip",
    ]
    if pie:
        argv.append("-fPIE")
    for dep in modules if root_deps is None else root_deps:
        argv += ["--dep", dep]
    argv += [x for d in includes for x in ("-I", str(d))] + [f"-Mroot={root}"]
    for dep, (path, dep_includes, *rest) in modules.items():
        argv += [x for d in dep_includes for x in ("-I", str(d))]
        for sub in rest[0] if rest else ():
            argv += ["--dep", sub]
        argv.append(f"-M{dep}={path}")
    argv.append(f"-femit-bin={out}")
    roots = [spec[0] for spec in modules.values()]
    b.command(
        [out],
        argv,
        inputs=[root],
        implicit=[*roots, *implicit],
        description=f"ZIG {out}",
    )
    return out


def asc_tool(b, name, source, wasm, manifest=None):
    """Build a single-file AssemblyScript tool with asc directly: the source is
    staged as app.ts beside the libc's wasmos.ts behind runtime.ts (as entry.ts),
    the layout runtime.ts imports, with what wasmos.ts imports: the event loop
    (eventloop.ts, coroutine.ts), the channel client (chan.ts, whose atomics
    need the threads feature) and the generated wasmos_imports.ts and
    wasmos_status.ts. Returns the .wap path, or None without asc."""
    if not lang_available(b, "as"):
        return None
    libc = b.root / "src/libc/assemblyscript"
    status = b.root / "abi/generated/assemblyscript/wasmos_status.ts"
    imports = b.root / "abi/generated/assemblyscript/wasmos_imports.ts"
    stage = f"asc_{name}_src"
    b.command(
        [wasm],
        [
            ["mkdir", "-p", stage],
            ["cp", source, f"{stage}/app.ts"],
            ["cp", libc / "wasmos.ts", f"{stage}/wasmos.ts"],
            ["cp", libc / "coroutine.ts", f"{stage}/coroutine.ts"],
            ["cp", libc / "eventloop.ts", f"{stage}/eventloop.ts"],
            ["cp", libc / "chan.ts", f"{stage}/chan.ts"],
            ["cp", libc / "runtime.ts", f"{stage}/entry.ts"],
            ["cp", status, f"{stage}/wasmos_status.ts"],
            ["cp", imports, f"{stage}/wasmos_imports.ts"],
            [
                b.tools["asc"],
                f"{stage}/entry.ts",
                "--target",
                "release",
                "-Osize",
                "--runtime",
                "minimal",
                "--enable",
                "threads",
                "--noAssert",
                "--outFile",
                wasm,
            ],
        ],
        inputs=[source],
        implicit=[
            libc / "wasmos.ts",
            libc / "coroutine.ts",
            libc / "eventloop.ts",
            libc / "chan.ts",
            libc / "runtime.ts",
            status,
            imports,
        ],
        description=f"ASC {wasm}",
    )
    return pack(b, name, wasm, manifest or b.src("linker.metadata"))


# The guest path of the examples volume (docs/architecture/42-system-volumes-
# and-search-paths.md, "Volume Layout"). An install() destination under it
# names that volume; scripts/system/BUILD.py esp() stages it as examples/.
EXAMPLES_MOUNT = "/examples/"


def install(b, dest, path):
    """Stage a build output or source file at `dest`, which names its volume:
    a relative path is on the system volume /wasmos, or on the ESP for the
    bootstrap files (e.g. "system/drivers/ata.wap", "kernel.elf"); an absolute
    path under /examples/ is on the examples volume (e.g.
    "/examples/probes/aotfat.wap"). A None path (a module whose language is
    switched off or has no tool) stages nothing and reports `dest` in the export
    "esp.files.off", as a switched-off component's would be; so does an
    /examples/ destination in a configuration without WASMOS_EXAMPLES_VOLUME."""
    if dest.startswith("/"):
        if not dest.startswith(EXAMPLES_MOUNT) or len(dest) == len(EXAMPLES_MOUNT):
            raise SystemExit(f"buildgen: install({dest!r}): no volume is mounted there")
        if not b.cfg.get("WASMOS_EXAMPLES_VOLUME", False):
            path = None
    if path is None:
        b.exports.setdefault("esp.files.off", []).append(dest)
        return
    b.exports.setdefault("esp.files", []).append((dest, str(path)))


def kernel_blob(b, payload):
    """Wrap a build-dir file as an ELF object for the kernel link.

    llvm-objcopy names the _binary_<file>_start/_end symbols after the input
    path as given, so it runs in the build directory on the bare filename."""
    payload = Path(payload)
    blob = f"{payload.stem}_blob.o"
    b.command(
        [blob],
        [
            b.tools["llvm-objcopy"],
            "--input-target=binary",
            f"--output-target={arch(b.cfg).objcopy_target}",
            f"--binary-architecture={arch(b.cfg).objcopy_binary_arch}",
            str(payload),
            blob,
        ],
        inputs=[str(payload)],
        description=f"BLOB {blob}",
    )
    return blob


# The doom example's WAD packs (Kconfig choice WASMOS_GAMES_WAD_*): the archive
# scripts/fetch_doom_wads.py fetches, the WADs staged from it onto the games
# image (with their sizes in bytes), the pack's licence file, and the IWAD the
# app starts when its command line names none.
DOOM_WAD_PACKS = {
    "WASMOS_GAMES_WAD_FREEDOOM": (
        "freedoom",
        {"freedoom1.wad": 28795076, "freedoom2.wad": 28787748},
        "COPYING.txt",
        "freedoom1.wad",
    ),
    "WASMOS_GAMES_WAD_FREEDOOM1": (
        "freedoom",
        {"freedoom1.wad": 28795076},
        "COPYING.txt",
        "freedoom1.wad",
    ),
    "WASMOS_GAMES_WAD_FREEDOOM2": (
        "freedoom",
        {"freedoom2.wad": 28787748},
        "COPYING.txt",
        "freedoom2.wad",
    ),
    "WASMOS_GAMES_WAD_FREEDM": (
        "freedm",
        {"freedm.wad": 22218796},
        "COPYING.txt",
        "freedm.wad",
    ),
    "WASMOS_GAMES_WAD_SHAREWARE": (
        "doom1",
        {"doom1.wad": 4196020},
        "DOOM1-LICENSE.txt",
        "doom1.wad",
    ),
}


def doom_wad_pack(cfg):
    """(archive, {wad: bytes}, licence file, default IWAD) of the configured
    pack, or (None, {}, "", "") when the games image is off or the pack is
    "None"."""
    if not cfg.get("WASMOS_GAMES_IMAGE", False):
        return None, {}, "", ""
    for symbol, pack in DOOM_WAD_PACKS.items():
        if cfg.get(symbol, False):
            return pack
    return None, {}, "", ""


def doom_extra_wads(cfg):
    """{name on the image: host path} for WASMOS_GAMES_EXTRA_WAD_DIR's *.wad
    files, names lower-cased. Read at configure time."""
    if not cfg.get("WASMOS_GAMES_IMAGE", False):
        return {}
    directory = cfg.get("WASMOS_GAMES_EXTRA_WAD_DIR", "") or ""
    if not directory:
        return {}
    root = Path(os.path.expanduser(directory))
    if not root.is_dir():
        raise SystemExit(f"WASMOS_GAMES_EXTRA_WAD_DIR={directory!r} is not a directory")
    return {
        p.name.lower(): p
        for p in sorted(root.iterdir())
        if p.is_file() and p.suffix.lower() == ".wad"
    }


def doom_default_iwad(cfg) -> str:
    """WASMOS_DOOM_IWAD, else the pack's IWAD; empty lets Doom search."""
    explicit = cfg.get("WASMOS_DOOM_IWAD", "") or ""
    return explicit or doom_wad_pack(cfg)[3]
