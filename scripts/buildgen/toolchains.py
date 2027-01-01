"""Toolchain discovery and per-target compile profiles.

A profile is one target class -- UEFI loader, kernel, ring-3 native probe,
wasm32 guest, host tool -- with its compiler, the flags every object of that
class shares, and its linker. Manifests pick a profile by name and add only
component-specific flags. A new architecture is a new set of profiles here.
"""

from __future__ import annotations

import os
import platform
import re
import shutil
import subprocess
import sys
from dataclasses import dataclass, field
from pathlib import Path

LLVM_HINTS = [
    "/opt/homebrew/opt/llvm/bin",
    "/usr/local/opt/llvm/bin",
    "/opt/homebrew/bin",
    "/usr/local/bin",
]
LLD_HINTS = ["/opt/homebrew/opt/lld/bin", "/usr/local/opt/lld/bin"]


OVMF_CODE_CANDIDATES = [
    "/usr/share/OVMF/OVMF_CODE.fd",
    "/usr/share/OVMF/OVMF_CODE_4M.fd",
    "/usr/share/edk2/ovmf/OVMF_CODE.fd",
    "/usr/share/edk2/x64/OVMF_CODE.4m.fd",
    "/opt/homebrew/share/OVMF/OVMF_CODE.fd",
    "/usr/local/share/OVMF/OVMF_CODE.fd",
    "/opt/homebrew/share/qemu/edk2-x86_64-code.fd",
    "/opt/homebrew/share/qemu/edk2-i386-code.fd",
    "/usr/local/share/qemu/edk2-x86_64-code.fd",
    "/usr/local/share/qemu/edk2-i386-code.fd",
    "/opt/homebrew/share/qemu/edk2-x86_64-secure-code.fd",
    "/usr/local/share/qemu/edk2-x86_64-secure-code.fd",
    "/opt/homebrew/share/edk2-ovmf/OVMF_CODE.fd",
    "/usr/local/share/edk2-ovmf/OVMF_CODE.fd",
    "/opt/homebrew/share/edk2/OVMF/OVMF_CODE.fd",
    "/usr/local/share/edk2/OVMF/OVMF_CODE.fd",
]
OVMF_VARS_CANDIDATES = [
    "/usr/share/OVMF/OVMF_VARS.fd",
    "/opt/homebrew/share/OVMF/OVMF_VARS.fd",
    "/usr/local/share/OVMF/OVMF_VARS.fd",
    "/opt/homebrew/share/qemu/edk2-x86_64-vars.fd",
    "/opt/homebrew/share/qemu/edk2-i386-vars.fd",
    "/usr/local/share/qemu/edk2-x86_64-vars.fd",
    "/usr/local/share/qemu/edk2-i386-vars.fd",
    "/opt/homebrew/share/edk2-ovmf/OVMF_VARS.fd",
    "/usr/local/share/edk2-ovmf/OVMF_VARS.fd",
    "/opt/homebrew/share/edk2/OVMF/OVMF_VARS.fd",
    "/usr/local/share/edk2/OVMF/OVMF_VARS.fd",
]


# edk2 for QEMU virt (aarch64). Both images must be the 64 MiB pflash size the
# machine expects; Homebrew and Debian (qemu-efi-aarch64) ship them padded.
AAVMF_CODE_CANDIDATES = [
    "/opt/homebrew/share/qemu/edk2-aarch64-code.fd",
    "/usr/local/share/qemu/edk2-aarch64-code.fd",
    "/usr/share/AAVMF/AAVMF_CODE.fd",
    "/usr/share/qemu/edk2-aarch64-code.fd",
    "/usr/share/edk2/aarch64/QEMU_EFI-pflash.raw",
    "/usr/share/edk2/aarch64/QEMU_CODE.fd",
]


@dataclass(frozen=True)
class Arch:
    """Everything that differs per target architecture outside the sources:
    compiler targets and ABI flags, the ELF format kernel blobs are wrapped in,
    the UEFI boot file name, and the QEMU machine a tree boots on. buildgen,
    the manifests and the QEMU harness (scripts/qemu_test_framework.py) all read
    this table, so an architecture is described exactly once."""

    name: str
    # Kernel and native ring-3 code.
    triple: str
    efi_triple: str
    efi_boot_name: str
    # Code-model and ABI flags every kernel object carries.
    kernel_flags: tuple
    # ABI flags every native ring-3 object carries.
    native_flags: tuple
    zig_target: str
    # llvm-objcopy --output-target / --binary-architecture for a raw blob.
    objcopy_target: str
    objcopy_binary_arch: str
    # src/shared/coroutines/<file>: the native coroutine context switch.
    coroutine_asm: str
    # buildgen-tools.json keys of the QEMU binary and its firmware images.
    qemu_tool: str
    firmware_code_tool: str
    firmware_vars_tool: str
    # Machine and CPU arguments; the harness adds -accel per host.
    qemu_machine: tuple
    # Whether the machine has an IDE controller (the ata driver's WFS unit).
    qemu_ide: bool
    # Whether a virtio-net device keeps QEMU's option ROM. The ROM QEMU ships
    # (efi-virtio.rom) is an x86 iPXE image: aarch64 firmware cannot run it,
    # and a distribution QEMU without it refuses to start the device.
    qemu_nic_option_rom: bool
    # The display device, when the machine has none by default. x86 QEMU
    # brings a VGA adapter; QEMU virt has no display and gets a virtio GPU,
    # whose blit-only GOP makes the boot loader allocate the scanout and the
    # virtio_gpu driver present it. A session may replace it
    # (QemuConfig.display_devices): ramfb for runtime mode setting.
    qemu_display: tuple
    # Keyboard and mouse devices, when the machine has none by default. x86
    # QEMU brings a PS/2 controller; QEMU virt has none, and virtio-input
    # gives it both. The fixed slots keep every other device where it is: a
    # virtio-blk disk's identity is derived from its slot.
    qemu_input: tuple
    # WARP's code generator for this architecture. The kernel's WARP and the
    # warp_aot-<arch> host tool both name it explicitly, so an AOT binary and
    # the in-kernel JIT come from the same backend whatever the build host.
    warp_jit_target: str


# WARP configuration that changes the code its compiler emits. The kernel's
# WARP (warp_cxx below) and the warp_aot host tools (src/tools/warp_aot) must
# agree on every one, or an AOT binary does not match what the kernel's JIT
# expects; both take them from here.
WARP_CODEGEN_DEFINES = (
    "-DACTIVE_STACK_OVERFLOW_CHECK=1",
    "-DLINEAR_MEMORY_BOUNDS_CHECKS=1",
)


ARCHES = {
    "x86_64": Arch(
        name="x86_64",
        triple="x86_64-elf",
        efi_triple="x86_64-unknown-uefi",
        efi_boot_name="BOOTX64.EFI",
        # The kernel is linked in the top 2 GiB (-mcmodel=kernel) and takes
        # interrupts on the current stack, so it must not use a red zone.
        kernel_flags=("-mno-red-zone", "-mcmodel=kernel", "-m64"),
        native_flags=("-mno-red-zone", "-mcmodel=small"),
        zig_target="x86_64-freestanding",
        objcopy_target="elf64-x86-64",
        objcopy_binary_arch="i386:x86-64",
        coroutine_asm="coroutines_x86_64.S",
        qemu_tool="qemu",
        firmware_code_tool="ovmf-code",
        firmware_vars_tool="ovmf-vars",
        qemu_machine=(),
        qemu_ide=True,
        qemu_nic_option_rom=True,
        qemu_display=(),
        qemu_input=(),
        warp_jit_target="-DJIT_TARGET_X86_64",
    ),
    "aarch64": Arch(
        name="aarch64",
        triple="aarch64-elf",
        # clang has no aarch64 UEFI triple. The Windows one emits the same
        # PE/COFF for lld-link, and Windows on Arm's calling convention is
        # AAPCS64, which is what UEFI firmware on aarch64 uses.
        efi_triple="aarch64-unknown-windows",
        efi_boot_name="BOOTAA64.EFI",
        # The small model reaches symbols through ADRP (+/-4 GiB PC-relative),
        # which holds for a kernel linked anywhere in the TTBR1 half. AAPCS64
        # has no red zone. Kernel C and C++ use no FP/SIMD register
        # (-mgeneral-regs-only, profiles()); entry still enables FP/SIMD at
        # EL1 (CPACR_EL1.FPEN), since the exception vectors and the context
        # switch save and load the user FP/SIMD state.
        kernel_flags=("-mcmodel=small",),
        native_flags=("-mcmodel=small",),
        zig_target="aarch64-freestanding",
        objcopy_target="elf64-littleaarch64",
        objcopy_binary_arch="aarch64",
        coroutine_asm="coroutines_aarch64.S",
        qemu_tool="qemu-aarch64",
        firmware_code_tool="aavmf-code",
        firmware_vars_tool="aavmf-vars",
        # GICv3 explicitly: QEMU virt defaults to a GICv2. A harness session
        # replaces the version with QemuConfig.gic_version /
        # WASMOS_QEMU_GIC_VERSION (scripts/qemu_test_framework.py).
        # `-boot menu=on,splash-time=0` publishes fw_cfg etc/boot-menu-wait = 0,
        # which edk2's ArmVirtQemu takes as its boot-manager timeout; without it
        # the firmware waits 5 s for a key before booting the ESP's loader.
        # x86 OVMF has no such wait, so the x86_64 machine does not need it.
        qemu_machine=("-M", "virt,gic-version=3", "-boot", "menu=on,splash-time=0"),
        qemu_ide=False,
        qemu_nic_option_rom=False,
        qemu_display=("-device", "virtio-gpu-pci"),
        qemu_input=(
            "-device",
            "virtio-keyboard-pci,id=vkbd,addr=0x1c",
            "-device",
            "virtio-mouse-pci,id=vmouse,addr=0x1d",
        ),
        warp_jit_target="-DJIT_TARGET_AARCH64",
    ),
}


def arch(cfg) -> Arch:
    """The target architecture a configuration selects."""
    return ARCHES["aarch64" if cfg.WASMOS_ARCH_AARCH64 else "x86_64"]


def _first_existing(candidates: list[str]) -> str:
    return next((c for c in candidates if Path(c).is_file()), "")


def _find(name: str, hints: list[str], required=True) -> str | None:
    for d in hints:
        p = Path(d) / name
        if p.is_file() and os.access(p, os.X_OK):
            return str(p)
    p = shutil.which(name)
    if p:
        return p
    if required:
        raise SystemExit(
            f"buildgen: {name} not found (searched {', '.join(hints)} and PATH)"
        )
    return None


# The Zig release the tree is written against; CI pins the same one
# (ZIG_VERSION in .github/workflows/ci.yml and quality.yml). Zig breaks its
# language and std between minor releases, so another one fails deep inside the
# build rather than at configure.
ZIG_SERIES = "0.17."


def check_zig_version(zig: str) -> None:
    version = subprocess.run(
        [zig, "version"], capture_output=True, text=True
    ).stdout.strip()
    if not version.startswith(ZIG_SERIES):
        raise SystemExit(
            f"buildgen: {zig} is Zig {version or '(unknown)'}, the tree needs "
            f"{ZIG_SERIES}x; pass --zig <path> to configure"
        )


# The Rust release the Cargo-built libraries (cargo_wasm_module in
# wasmos_rules.py: libvector.wlp, the rust_wlp example) are built and linted
# with. Pinned because the build rebuilds core and alloc from the toolchain's
# rust-src (-Zbuild-std) and reads the standard library's crates.io
# dependencies from a vendor directory synced against that rust-src's lockfile
# (scripts/fetch_cargo_vendor.py): another release has another lockfile and
# other unstable-flag behavior. A stable release with RUSTC_BOOTSTRAP=1 enables
# the two unstable flags the build uses (-Zbuild-std, -Zdefault-visibility).
# CI installs the same release (.github/scripts/install-rust.sh reads this
# line). Modules wasmos-rustc builds use the configured rustc, whatever its
# release.
RUST_LIBRARY_TOOLCHAIN = "1.94.0"

# Every Cargo crate in the tree, relative to the source root. One vendor set
# serves them all (scripts/fetch_cargo_vendor.py), keyed on each one's
# manifest and lockfile; scripts/quality.sh formats and lints each.
CARGO_CRATES = (
    "src/libvector",
    "src/shared/rust/libc_alloc",
    "examples/rust/rust_wlp",
)


def _rustc_release(rustc: str) -> str:
    """The release `rustc --version` names ("1.94.0"), or "" when it does not
    run."""
    try:
        out = subprocess.run(
            [rustc, "--version"], capture_output=True, text=True, check=True
        ).stdout.split()
    except (OSError, subprocess.CalledProcessError):
        return ""
    return out[1] if len(out) > 1 else ""


def find_rust_library_toolchain(overrides: dict[str, str], home: str) -> str:
    """The cargo of RUST_LIBRARY_TOOLCHAIN, whose rustc lies beside it: the
    --cargo override (refused when its rustc is another release), else the
    rustup toolchain of that release when rustup has it installed (this never
    installs one), else the cargo on PATH when its rustc is that release. ""
    when there is none; cargo_wasm_module then fails the build naming what is
    missing."""
    override = overrides.get("cargo")
    if override:
        release = _rustc_release(str(Path(override).parent / "rustc"))
        if release != RUST_LIBRARY_TOOLCHAIN:
            raise SystemExit(
                f"buildgen: --cargo={override}: the rustc beside it is "
                f"{release or 'missing'}, the Rust libraries need "
                f"{RUST_LIBRARY_TOOLCHAIN} (RUST_LIBRARY_TOOLCHAIN in "
                "scripts/buildgen/toolchains.py)"
            )
        return override
    rustup = _find("rustup", [f"{home}/.cargo/bin"], required=False)
    if rustup:
        listing = subprocess.run(
            [rustup, "toolchain", "list", "-v"], capture_output=True, text=True
        ).stdout
        for line in listing.splitlines():
            fields = line.split()
            if fields and fields[0].startswith(f"{RUST_LIBRARY_TOOLCHAIN}-"):
                cargo = Path(fields[-1]) / "bin" / "cargo"
                if cargo.is_file():
                    return str(cargo)
        return ""
    cargo = _find("cargo", [f"{home}/.cargo/bin"], required=False)
    if cargo and _rustc_release(str(Path(cargo).parent / "rustc")) == (
        RUST_LIBRARY_TOOLCHAIN
    ):
        return cargo
    return ""


def checkout_root(srcdir: Path) -> Path:
    """The main working tree of the checkout `srcdir` belongs to: `srcdir`
    itself, or, for a linked git worktree, the tree that holds the repository
    (`.git` there is a file naming a directory whose `commondir` leads to it)."""
    dotgit = srcdir / ".git"
    try:
        text = dotgit.read_text().strip() if dotgit.is_file() else ""
        if text.startswith("gitdir:"):
            gitdir = (srcdir / text[len("gitdir:") :].strip()).resolve()
            common = (gitdir / (gitdir / "commondir").read_text().strip()).resolve()
            if common.name == ".git":
                return common.parent
    except OSError:
        pass
    return srcdir


def ccache_choice(value: str) -> str | None:
    """The form a `--ccache` argument is recorded in: None for "auto" (no
    record: the ccache on PATH, when there is one), "none" for `--no-ccache`,
    else the absolute path of the named executable. A bare name is looked up
    on PATH, anything else is taken relative to the working directory; the
    compile edges run in the build directory, so the record is absolute."""
    if value == "auto":
        return None
    if value == "none":
        return value
    path = shutil.which(os.path.abspath(value) if os.sep in value else value)
    if not path:
        raise SystemExit(f"buildgen: --ccache {value}: not an executable")
    return os.path.abspath(path)


def find_ccache(overrides: dict[str, str]) -> str:
    """The ccache the compile edges are launched through, as an absolute
    path, or "" for none: the recorded choice (ccache_choice), else the one
    on PATH."""
    choice = overrides.get("ccache", "")
    if choice == "none":
        return ""
    if choice:
        return ccache_choice(choice)
    path = shutil.which("ccache")
    return os.path.abspath(path) if path else ""


def ccache_environment(srcdir: Path) -> list[str]:
    """The NAME=VALUE settings every cached compile runs under. They are part
    of the command, so a build directory behaves the same from any shell.

    CCACHE_DIR: one cache per checkout, <main worktree>/.cache/ccache, shared
    by its build directories and linked worktrees. ccache reads that
    directory's ccache.conf (the size limit `ccache -M` writes) and not the
    user's own.

    CCACHE_BASEDIR: paths under the source tree are passed to the compiler
    relative to the build directory, so two build directories at the same
    depth -- in one worktree or in two -- compile the same command line and
    share results. Paths the compiler records (__FILE__, DWARF file names)
    are then relative as well.

    CCACHE_NOHASHDIR: the build directory is not part of the key of an object
    with debug information (-g: kernel and loader). Those profiles compile
    with -ffile-compilation-dir=. under ccache (profiles()), so the object
    does not name the build directory that compiled it.

    CCACHE_DEPEND: the key's inputs are the files the compiler's own depfile
    lists (every compile edge passes -MD), not the ones named in preprocessor
    output. A file read by #embed appears only in the depfile; without depend
    mode ccache (4.13) returns the object built from its previous content.
    """
    return [
        f"CCACHE_DIR={checkout_root(srcdir) / '.cache/ccache'}",
        f"CCACHE_BASEDIR={srcdir}",
        "CCACHE_NOHASHDIR=1",
        "CCACHE_DEPEND=1",
    ]


def compiler_launcher(srcdir: Path, tools: dict) -> list[str]:
    """The argv prefix of a C/C++ compile edge: empty without ccache, else
    `env <settings> <ccache>`. compile_commands.json never carries it."""
    ccache = tools.get("ccache")
    if not ccache:
        return []
    return ["env", *ccache_environment(srcdir), ccache]


def discover(overrides: dict[str, str], srcdir: Path) -> dict[str, str]:
    """Resolve every external tool once, at configure time. The result is
    stored in the build directory, so regeneration never re-probes PATH and a
    build directory keeps the toolchain it was configured with."""
    tools: dict[str, str] = {}
    clang = overrides.get("clang") or _find("clang", LLVM_HINTS)
    version = subprocess.run(
        [clang, "--version"], capture_output=True, text=True
    ).stdout
    if "Apple clang" in version:
        raise SystemExit(
            "buildgen: AppleClang cannot build UEFI targets. Install LLVM clang "
            "and pass --clang=/path/to/llvm/bin/clang."
        )
    # C23 #embed (the workbench embeds its desktop icons) needs clang 19.
    major = re.search(r"clang version (\d+)", version)
    if major and int(major.group(1)) < 19:
        raise SystemExit(
            f"buildgen: {clang} is clang {major.group(1)}; the tree needs LLVM "
            "clang 19 or newer (pass --clang=/path/to/llvm/bin/clang)."
        )
    bindir = str(Path(clang).parent)
    hints = [bindir] + LLVM_HINTS
    tools["clang"] = clang
    tools["clangxx"] = overrides.get("clangxx") or _find("clang++", hints)
    tools["ld.lld"] = overrides.get("ld.lld") or _find(
        "ld.lld", [bindir] + LLD_HINTS + LLVM_HINTS
    )
    tools["lld-link"] = overrides.get("lld-link") or _find(
        "lld-link", [bindir] + LLD_HINTS + LLVM_HINTS
    )
    for t in (
        "llvm-objcopy",
        "llvm-nm",
        "llvm-ar",
        "llvm-ranlib",
        "llvm-strip",
        "llvm-objdump",
    ):
        tools[t] = overrides.get(t) or _find(t, hints)
    tools["wasm-ld"] = (
        overrides.get("wasm-ld")
        or _find("wasm-ld", [bindir] + LLD_HINTS + LLVM_HINTS, required=False)
        or ""
    )
    tools["ccache"] = find_ccache(overrides)
    tools["clang-resource-dir"] = subprocess.run(
        [tools["clangxx"], "-print-resource-dir"], capture_output=True, text=True
    ).stdout.strip()

    # Guest-language toolchains are optional: the SDK records whatever exists
    # and its wrappers report a missing one when invoked. A zig that is found
    # must be of ZIG_SERIES, since the native services compile with it too.
    home = os.path.expanduser("~")
    tools["zig"] = (
        overrides.get("zig")
        or _find("zig", [bindir, f"{home}/bin", f"{home}/.local/bin"], required=False)
        or ""
    )
    if tools["zig"]:
        check_zig_version(tools["zig"])
    tools["asc"] = (
        overrides.get("asc")
        or _find("asc", [str(srcdir / "node_modules/.bin"), bindir], required=False)
        or ""
    )
    tools["rustc"] = (
        overrides.get("rustc")
        or _find("rustc", [f"{home}/.cargo/bin"], required=False)
        or ""
    )
    # cargo of the pinned release builds and lints the Rust libraries
    # (cargo_wasm_module in wasmos_rules.py); a module wasmos-rustc builds
    # needs only rustc. Their crates.io sources are vendored into sets in the
    # checkout's cargo-vendor cache (scripts/fetch_cargo_vendor.py).
    tools["cargo"] = find_rust_library_toolchain(overrides, home)
    tools["cargo-vendor-cache"] = str(checkout_root(srcdir) / ".cache/cargo-vendor")
    tools["tinygo"] = (
        overrides.get("tinygo") or _find("tinygo", [], required=False) or ""
    )
    tools["wasm-opt"] = (
        overrides.get("wasm-opt")
        or _find("wasm-opt", [str(srcdir / "node_modules/.bin")], required=False)
        or ""
    )
    # Quality-gate tools (scripts/quality.sh); each language's checks need only
    # its own. CLANG_FORMAT in the environment pins the formatter version.
    tools["clang-format"] = (
        overrides.get("clang-format")
        or os.environ.get("CLANG_FORMAT")
        or _find("clang-format", hints, required=False)
        or ""
    )
    # Directory providing clang-tidy/*.h when the LLVM install lacks them (CI
    # fetches clang-tools-extra); the plugin build adds it to its includes.
    tools["clang-tidy-include"] = overrides.get("clang-tidy-include") or os.environ.get(
        "WASMOS_CLANG_TIDY_INCLUDE_DIR", ""
    )
    for t in ("clang-tidy", "llvm-config"):
        tools[t] = overrides.get(t) or _find(t, hints, required=False) or ""
    # black/ruff usually live beside the Python that runs configure (a venv).
    pybin = str(Path(sys.executable).parent)
    for t in ("gofmt", "go", "rustfmt", "black", "ruff"):
        tools[t] = (
            overrides.get(t)
            or _find(t, [pybin, f"{home}/.cargo/bin"], required=False)
            or ""
        )
    tools["host-os"] = platform.system()
    tools["qemu"] = (
        overrides.get("qemu") or _find("qemu-system-x86_64", [], required=False) or ""
    )
    tools["qemu-aarch64"] = (
        overrides.get("qemu-aarch64")
        or _find("qemu-system-aarch64", [], required=False)
        or ""
    )
    tools["ovmf-code"] = overrides.get("ovmf-code") or _first_existing(
        OVMF_CODE_CANDIDATES
    )
    tools["ovmf-vars"] = overrides.get("ovmf-vars") or _first_existing(
        OVMF_VARS_CANDIDATES
    )
    # No aarch64 vars store is discovered: without one edk2 keeps its variables
    # in RAM, and a shared, writable store would carry state between boots.
    tools["aavmf-code"] = overrides.get("aavmf-code") or _first_existing(
        AAVMF_CODE_CANDIDATES
    )
    tools["aavmf-vars"] = overrides.get("aavmf-vars") or ""
    # An i386 vars store beside x86_64 firmware hangs the boot; drop it.
    if "i386" in tools["ovmf-vars"] and "x86_64" in tools["ovmf-code"]:
        tools["ovmf-vars"] = ""
    return tools


@dataclass
class Toolchain:
    name: str
    cc: str
    cxx: str
    ld: str
    ar: str
    cflags: list[str] = field(default_factory=list)
    cxxflags: list[str] = field(default_factory=list)
    asflags: list[str] = field(default_factory=list)
    ldflags: list[str] = field(default_factory=list)


KERNEL_OPT_FLAGS = {
    "WASMOS_KERNEL_OPT_O0": "-O0",
    "WASMOS_KERNEL_OPT_O1": "-O1",
    "WASMOS_KERNEL_OPT_O2": "-O2",
    "WASMOS_KERNEL_OPT_OS": "-Os",
}


def kernel_opt_flag(cfg) -> str:
    """The clang optimization flag of the WASMOS_KERNEL_OPT_* symbol the
    Kconfig choice selected (Kconfig selects exactly one)."""
    return next(f for s, f in KERNEL_OPT_FLAGS.items() if cfg.get(s, False))


def profiles(srcdir: Path, cfg, tools: dict) -> dict[str, Toolchain]:
    clang, clangxx = tools["clang"], tools["clangxx"]
    target = arch(cfg)
    libc_inc = srcdir / "src/libc/include"
    cast_h = str(libc_inc / "wasmos_cast.h")
    lld_dir = str(Path(tools["ld.lld"]).parent)
    lld_link_dir = str(Path(tools["lld-link"]).parent)

    common = [
        "-ffreestanding",
        "-fno-stack-protector",
        "-fno-builtin",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-Wno-error=c23-extensions",
        "-g",
    ]
    if tools.get("ccache"):
        # A cached object is reused in other build directories and worktrees
        # (ccache_environment), so its compilation directory (DW_AT_comp_dir, and the
        # command line CodeView records for the loader) is "." rather than the
        # directory that compiled it first; with the relative file names
        # CCACHE_BASEDIR produces, debug information resolves from whichever
        # build directory holds the object.
        common.append("-ffile-compilation-dir=.")
    trace = f"-DWASMOS_TRACE={cfg.flag('WASMOS_TRACE')}"

    # UEFI loader: PE/COFF via lld-link, compiled and linked in one step.
    efi = common + [
        "-target",
        target.efi_triple,
        "-fshort-wchar",
        *(["-mno-red-zone"] if target.name == "x86_64" else []),
        # The Windows triple (aarch64) emits __chkstk probes for large frames;
        # firmware provides no such routine.
        *(["-mno-stack-arg-probe"] if target.name != "x86_64" else []),
        f"-B{Path(clang).parent}",
        "-include",
        cast_h,
    ]
    if lld_link_dir != str(Path(clang).parent):
        efi.append(f"-B{lld_link_dir}")
    efi_ld = [
        "-g",
        "-target",
        target.efi_triple,
        f"-B{Path(clang).parent}",
        "-fuse-ld=lld-link",
        "-Wl,/subsystem:efi_application",
        "-Wl,/entry:efi_main",
        # The Windows triple (aarch64) names the MSVC runtime libraries as
        # defaults; a UEFI application links none.
        *(["-nostdlib", "-Wl,/nodefaultlib"] if target.name != "x86_64" else []),
    ]
    if lld_link_dir != str(Path(clang).parent):
        efi_ld.append(f"-B{lld_link_dir}")

    kernel = common + [
        "-target",
        target.triple,
        *target.kernel_flags,
        # Selects include/arch/<arch>/ in the arch selection headers. Keyed on
        # this rather than on __aarch64__ so a host unit-test build on an arm64
        # host keeps the headers it tests.
        f"-DWASMOS_ARCH_{target.name.upper()}=1",
        "-fno-jump-tables",
        f"-I{srcdir / 'libs/warp'}",
        f"-I{srcdir / 'src/kernel'}",
        f"-I{srcdir / 'src/kernel/include'}",
        f"-I{srcdir / 'src/shared'}",
        f"-I{srcdir / 'src/drivers/include'}",
        f"-I{srcdir / 'abi/generated/c'}",
        f"-B{lld_dir}",
        "-DWASMOS_ENABLE_PREEMPT_GUARD=1",
        "-DWASMOS_ENABLE_SAFEPOINT=1",
        "-include",
        cast_h,
        "-fno-omit-frame-pointer",
        trace,
        f"-DWASMOS_RING3_SMOKE_DEFAULT={cfg.flag('WASMOS_RING3_SMOKE')}",
        f"-DWASMOS_RING3_THREAD_LIFECYCLE_SMOKE_DEFAULT={cfg.flag('WASMOS_RING3_THREAD_LIFECYCLE_SMOKE')}",
        f"-DWASMOS_PM_TEST_HOOKS={cfg.flag('WASMOS_PM_TEST_HOOKS')}",
        f"-DWASMOS_PM_LIST_IMPL={cfg.flag('WASMOS_PM_LIST_ARRAY_CHUNK')}",
        f"-DWASMOS_PM_LIST_ARRAY_CHUNK_CAP={cfg.get('WASMOS_PM_LIST_ARRAY_CHUNK_CAP', 16)}",
        f"-DWASMOS_IRQ_MODE={2 if cfg.WASMOS_IRQ_IOAPIC else 1 if cfg.WASMOS_IRQ_LAPIC else 0}",
        f"-DWASMOS_SMP={cfg.flag('WASMOS_SMP')}",
        f"-DWASMOS_SCHED_CALLER_CPU_BIAS={cfg.flag('WASMOS_SCHED_CALLER_CPU_BIAS')}",
        f"-DWASMOS_BOOT_SELFTESTS={cfg.flag('WASMOS_BOOT_SELFTESTS')}",
        f"-DWASMOS_TRACE_MEM={cfg.flag('WASMOS_TRACE_MEM')}",
        f"-DWASMOS_EXAMPLES_VOLUME={cfg.flag('WASMOS_EXAMPLES_VOLUME')}",
    ]
    if cfg.WASMOS_SCHED_SMP_STRESS:
        kernel.append("-DWASMOS_SCHED_SMP_STRESS=1")
    kernel.append(
        f"-DWASMOS_WARP_RUNTIME_LOAD_AOT={cfg.flag('WASMOS_WARP_RUNTIME_LOAD_AOT')}"
    )
    kernel.append(f"-DWASMOS_WARP_ARM64_LSE={cfg.flag('WASMOS_WARP_ARM64_LSE')}")
    kernel.append("-Wno-unused-parameter")

    # Code generation of every C and C++ object linked into kernel.elf; the
    # assembler sources take `kernel` alone.
    # - The optimization level is the WASMOS_KERNEL_OPT choice (Kconfig).
    # - -fno-strict-aliasing: kernel code reads one object through pointers
    #   of other types (packet and table parsing, page and frame headers), as
    #   Linux does, so type-based alias analysis must not reorder them.
    # - -mgeneral-regs-only: no FP/SIMD register holds kernel data, on either
    #   architecture and at every level. An interrupt taken in kernel mode
    #   saves no FP/SIMD register on x86_64 (docs/architecture/08, "FP/SIMD
    #   state"), so a handler that used them -- an optimized memcpy, a
    #   vectorized loop -- would corrupt the code it interrupted. It also
    #   keeps floating point out of the kernel: aarch64 refuses a float or
    #   double value at compile time, x86_64 lowers one to soft-float calls
    #   the kernel does not link.
    kernel_codegen = [kernel_opt_flag(cfg), "-fno-strict-aliasing"]
    kernel_c_codegen = kernel_codegen + ["-mgeneral-regs-only"]
    kernel_c = kernel + kernel_c_codegen
    # The vendored WARP runtime and compiler (kernel-warp-lib) hold wasm f32
    # and f64 values in C++ floats -- constants, globals, call arguments --
    # and libs/warp is not edited, so they keep the FP/SIMD registers for
    # that explicit floating point only: -mno-implicit-float forbids FP/SIMD
    # registers for anything else (memcpy expansion, vectorized integer
    # code). That code runs only in thread context, never in an interrupt
    # handler, and ring-0 code is never preempted (docs/architecture/07,
    # "Preemption Path"), so an interrupt cannot observe or lose those
    # registers. No WARP function with a float parameter or result is called
    # from kernel_c_codegen code: aarch64 refuses such a call at compile time, and
    # x86_64 would pass the value in the wrong registers.
    warp_lib_codegen = kernel_codegen + ["-mno-implicit-float"]

    # WARP is C++14 with exceptions and RTTI on (it uses both internally), and
    # its POSIX-facing includes resolve to the kernel's compat headers first.
    warp_compat = f"-I{srcdir / 'src/kernel/warp/compat'}"
    warp_cxx = kernel + [
        "-std=c++14",
        "-frtti",
        "-fexceptions",
        "-Wno-deprecated",
        "-Wno-unused-variable",
        target.warp_jit_target,
        *WARP_CODEGEN_DEFINES,
        "-DVB_POSIX",
        "-DVB_WIN32_OR_POSIX",
        "-DNVALGRIND",
        warp_compat,
        "-isystem",
        f"{tools['clang-resource-dir']}/include",
        "-Wno-macro-redefined",
        "-Wno-c++20-extensions",
        "-Wno-deprecated-copy",
        "-Wno-#pragma-messages",
        # ENABLE_ADVANCED_APIS exposes getFunctionSignatureByName, which the
        # ring-3 IRET path uses to locate the JIT wrapper entry.
        "-DENABLE_ADVANCED_APIS=1",
    ]

    # Ring-3 native probes: position-independent flat binaries the kernel embeds.
    probe = [
        f"--target={target.name}-unknown-none-elf",
        "-Os",
        "-ffreestanding",
        "-fno-builtin",
        "-fno-stack-protector",
        "-fno-asynchronous-unwind-tables",
        "-fno-unwind-tables",
        "-fomit-frame-pointer",
        # The flat image runs wherever the kernel maps it, so code must reach
        # its own functions and statics PC-relative, never by absolute address.
        "-fPIE",
        *(["-mno-red-zone"] if target.name == "x86_64" else []),
        "-nostdlib",
        f"-I{libc_inc}",
    ]

    # wasm32 guest objects. Must match what scripts/sdk/wasmos-clang passes for
    # application sources, or an archive object and its caller disagree about,
    # for example, WASMOS_TRACE.
    wasm32 = [
        "--target=wasm32-unknown-unknown",
        "-Oz",
        # Threads-proposal atomics (WARP executes the fence, the loads and
        # stores and the read-modify-writes; memory.atomic.wait/notify are not
        # decoded): guest acquire/release accesses become sequentially
        # consistent atomic accesses instead of plain ones that order nothing
        # on a weakly ordered CPU, and C11 read-modify-writes stay atomic.
        "-matomics",
        # Without the saturating float-to-int conversions (0xFC 0x00..0x07,
        # on in clang's default wasm CPU) clang emits the trapping
        # i32/i64.trunc forms. WARP executes both; the trapping form
        # is chosen because C leaves an out-of-range conversion undefined, and
        # a trap surfaces that bug where saturation would hide it.
        "-mno-nontrapping-fptoint",
        "-nostdlib",
        "-ffreestanding",
        "-fno-builtin",
        "-D__wasmos__=1",
        trace,
        "-include",
        cast_h,
        f"-I{srcdir / 'src/libui/include'}",
        f"-I{srcdir / 'src/libcbor/include'}",
        f"-I{srcdir / 'src/libvg/include'}",
        f"-I{srcdir / 'src/libtls/include'}",
        f"-I{srcdir / 'src/libz/include'}",
        f"-I{srcdir / 'src/libzstd/include'}",
        f"-I{srcdir / 'src/libbz2/include'}",
        f"-I{srcdir / 'src/liblzma/include'}",
        f"-I{srcdir / 'src/libcompress/include'}",
        f"-I{srcdir / 'src/libterm/include'}",
        f"-I{srcdir / 'src/libvector/include'}",
        f"-I{libc_inc}",
        f"-I{srcdir / 'src/libsys/wasm/include'}",
        f"-I{srcdir / 'src/drivers/include'}",
        # The vendored headers the SDK sysroot stages at its include root
        # (scripts/sdk_stage.py), so a module compiled here -- and its
        # compile-database entry, which lint and the IDE read -- sees what an
        # SDK build sees.
        f"-I{srcdir / 'libs/nanosvg/src'}",
        f"-I{srcdir / 'src/shared/tinyvg'}",
        f"-I{srcdir / 'libs/tinycbor/src'}",
        f"-I{srcdir / 'src/shared/tinycbor'}",
        f"-I{srcdir / 'libs/monocypher/src'}",
        f"-I{srcdir / 'libs/monocypher/src/optional'}",
    ]

    return {
        "efi": Toolchain(
            "efi", clang, clangxx, clang, tools["llvm-ar"], cflags=efi, ldflags=efi_ld
        ),
        "kernel": Toolchain(
            "kernel",
            clang,
            clangxx,
            tools["ld.lld"],
            tools["llvm-ar"],
            cflags=kernel_c,
            asflags=kernel,
            cxxflags=kernel_c
            + [
                "-fno-exceptions",
                "-fno-rtti",
                "-fno-threadsafe-statics",
                "-Wno-deprecated",
                # Kernel C++ uses no C++ standard library; without this the
                # aarch64 bare-metal driver resolves <stddef.h> to libc++'s
                # wrapper, which needs a hosted configuration.
                "-nostdinc++",
            ],
            ldflags=["-nostdlib"],
        ),
        # The kernel's WARP glue (src/kernel/warp, warp_driver.cpp).
        "kernel-warp": Toolchain(
            "kernel-warp",
            clang,
            clangxx,
            tools["ld.lld"],
            tools["llvm-ar"],
            cflags=kernel_c + [warp_compat],
            cxxflags=warp_cxx + kernel_c_codegen,
        ),
        # The vendored WARP sources (libs/warp).
        "kernel-warp-lib": Toolchain(
            "kernel-warp-lib",
            clang,
            clangxx,
            tools["ld.lld"],
            tools["llvm-ar"],
            cxxflags=warp_cxx + warp_lib_codegen,
        ),
        # Native ring-3 modules (framebuffer drivers, Zig/C services). Their
        # flag sets differ per module, so the profile carries only the target.
        "native": Toolchain(
            "native",
            clang,
            clangxx,
            tools["ld.lld"],
            tools["llvm-ar"],
            cflags=["-target", target.triple, *target.native_flags],
            asflags=["-target", target.triple],
        ),
        "probe": Toolchain(
            "probe",
            clang,
            clangxx,
            tools["ld.lld"],
            tools["llvm-ar"],
            cflags=probe,
            ldflags=["-nostdlib"],
        ),
        "wasm32": Toolchain(
            "wasm32", clang, clangxx, tools["wasm-ld"], tools["llvm-ar"], cflags=wasm32
        ),
        "host": Toolchain(
            "host",
            clang,
            clangxx,
            clang,
            tools["llvm-ar"],
            cflags=["-std=gnu11", "-O2"],
            cxxflags=["-O2"],
        ),
    }
