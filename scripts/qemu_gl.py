#!/usr/bin/env python3
"""A 3D-capable QEMU for virtio-gpu work: detection, a pinned download, and the
ESP image such a build boots from.

3D (virgl) needs `virtio-gpu-gl-pci` and a display that hosts a GL context.
Stock Homebrew QEMU on macOS has neither: its Cocoa display has no OpenGL path.
On macOS the supported build is the release of github.com/Samu-K/macos-qemu-ql
pinned below -- upstream QEMU with virglrenderer and ANGLE on Metal, display
`-display cocoa,gl=es`. The release is pinned in Kconfig (WASMOS_QEMU_GL_REPOSITORY,
WASMOS_QEMU_GL_RELEASE, WASMOS_QEMU_GL_SHA256); it is fetched into
<repo>/.cache/qemu-gl (gitignored), checked against the pinned SHA-256, and
never replaces the QEMU the test batteries run on. That build has no vvfat block driver, so the ESP directory
cannot be attached as `fat:rw:`; `esp-image` packs it into a FAT32 disk image
(hdiutil) instead.

configure calls detect_3d() and hint(); scripts/system/BUILD.py generates
`run-qemu-3d`, `fetch-qemu-gl` and the ESP image rule from this module.

Usage:
    qemu_gl.py fetch --repository URL --release TAG --sha256 HEX [--cache-dir DIR]
                                           download and unpack the pinned build
    qemu_gl.py check QEMU                  exit 0 when QEMU offers virtio-gpu-gl-pci
    qemu_gl.py hint ARCH --release TAG     print why run-qemu-3d cannot run; exit 1
    qemu_gl.py esp-image --src DIR --out IMG   pack an ESP tree into a FAT32 image
"""

import argparse
import dataclasses
import hashlib
import platform
import shutil
import subprocess
import sys
import tarfile
import tempfile
import urllib.request
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_CACHE = REPO_ROOT / ".cache" / "qemu-gl"


@dataclasses.dataclass(frozen=True)
class Pin:
    """The pinned release: the Kconfig symbols WASMOS_QEMU_GL_REPOSITORY,
    WASMOS_QEMU_GL_RELEASE and WASMOS_QEMU_GL_SHA256. A release `vX` of the
    repository publishes `macos-qemu-gl-X-macos-arm64.tar.xz`, which unpacks to
    `macos-qemu-gl-X/`; every release is unpacked into its own directory, so
    changing the pin keeps the builds already fetched."""

    repository: str
    release: str
    sha256: str

    @property
    def archive_dir(self) -> str:
        return "macos-qemu-gl-" + self.release.removeprefix("v")

    @property
    def archive(self) -> str:
        return f"{self.archive_dir}-macos-arm64.tar.xz"

    @property
    def url(self) -> str:
        return f"{self.repository}/releases/download/{self.release}/{self.archive}"


def pin_from_config(cfg) -> "Pin":
    """The pin a build directory's configuration (a buildgen Config) names."""
    return Pin(
        cfg.get("WASMOS_QEMU_GL_REPOSITORY", ""),
        cfg.get("WASMOS_QEMU_GL_RELEASE", ""),
        cfg.get("WASMOS_QEMU_GL_SHA256", ""),
    )


# Written into the unpacked tree, holding the archive's SHA-256, once it is
# complete; a tree without it (or for another archive) is unpacked again.
COMPLETE_MARKER = ".complete"

# The device a GL-capable QEMU offers, and the display each host hosts it on.
GL_DEVICE = "virtio-gpu-gl-pci"
GL_DISPLAY = {"Darwin": "cocoa,gl=es", "Linux": "gtk,gl=on"}


def local_binary(arch: str, pin: Pin, cache_dir: Path = DEFAULT_CACHE) -> Path:
    """Where the fetched build of `pin` keeps qemu-system-<arch>; it may not
    exist."""
    return cache_dir / pin.archive_dir / "bin" / f"qemu-system-{arch}"


def offers_gl_device(qemu: str) -> bool:
    """Whether `qemu -device help` lists GL_DEVICE. False for an empty path, a
    binary that does not run, or one that does not answer within 15 s."""
    if not qemu:
        return False
    try:
        result = subprocess.run(
            [qemu, "-device", "help"],
            capture_output=True,
            text=True,
            timeout=15,
            check=False,
        )
    except (OSError, subprocess.TimeoutExpired):
        return False
    return f'"{GL_DEVICE}"' in result.stdout


def detect_3d(qemu: str, arch: str, pin: Pin, cache_dir: Path = DEFAULT_CACHE) -> str:
    """The QEMU binary run-qemu-3d uses for `arch`: `qemu` itself when it offers
    the GL device, else the fetched build of `pin` when that exists and does,
    else ""."""
    if offers_gl_device(qemu):
        return qemu
    fetched = local_binary(arch, pin, cache_dir)
    if fetched.is_file() and offers_gl_device(str(fetched)):
        return str(fetched)
    return ""


def gl_display(host_os: str) -> str:
    """The -display argument hosting the GL context on `host_os`, or "" when the
    host has no supported one."""
    return GL_DISPLAY.get(host_os, "")


def hint(
    arch: str, qemu: str, pin: Pin, builddir: str = "<build-dir>", host_os: str = ""
) -> str:
    """What to do when no 3D-capable QEMU was found for `arch`."""
    host_os = host_os or platform.system()
    lines = [
        f"3D (virgl) is unavailable: {qemu or 'qemu-system-' + arch} does not offer {GL_DEVICE}."
    ]
    if host_os == "Darwin":
        lines += [
            "Stock QEMU on macOS has no OpenGL display. A virgl build (QEMU with",
            f"virglrenderer and ANGLE on Metal) is published at {pin.repository}.",
            f"Fetch release {pin.release} into {DEFAULT_CACHE.relative_to(REPO_ROOT)} (checksum-pinned; the",
            "QEMU the tests use is unchanged) with:",
            f"    ninja -C {builddir} fetch-qemu-gl",
        ]
    else:
        lines += [
            "Install a QEMU built with virglrenderer and OpenGL (Debian/Ubuntu:",
            "qemu-system-modules-opengl), or pass --qemu/--qemu-aarch64 to configure.",
        ]
    return "\n".join(lines)


def _sha256(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def fetch(pin: Pin, cache_dir: Path = DEFAULT_CACHE) -> Path:
    """Download the archive of `pin` into `cache_dir` unless a copy with the
    pinned checksum is there, verify it, and unpack it beside it. Returns the
    unpacked directory. Raises RuntimeError on a checksum mismatch or an
    archive member that would land outside `cache_dir`."""
    cache_dir.mkdir(parents=True, exist_ok=True)
    archive = cache_dir / pin.archive
    if not archive.is_file() or _sha256(archive) != pin.sha256:
        print(f"qemu_gl: downloading {pin.url}")
        with tempfile.NamedTemporaryFile(dir=cache_dir, delete=False) as tmp:
            with urllib.request.urlopen(pin.url, timeout=120) as resp:
                shutil.copyfileobj(resp, tmp)
            partial = Path(tmp.name)
        digest = _sha256(partial)
        if digest != pin.sha256:
            partial.unlink()
            raise RuntimeError(
                f"{pin.archive}: SHA-256 {digest} is not the pinned {pin.sha256}"
            )
        partial.replace(archive)
    target = cache_dir / pin.archive_dir
    marker = target / COMPLETE_MARKER
    if not marker.is_file() or marker.read_text().strip() != pin.sha256:
        # Unpacked into a staging directory, marked complete, then moved into
        # place: an interrupted unpack leaves only the staging directory, which
        # the next fetch discards, never a partial tree it would call ready.
        staging = Path(tempfile.mkdtemp(prefix=".unpack-", dir=cache_dir))
        try:
            root = staging.resolve()
            with tarfile.open(archive, "r:xz") as tar:
                for member in tar.getmembers():
                    dest = (staging / member.name).resolve()
                    if root not in dest.parents and dest != root:
                        raise RuntimeError(
                            f"{pin.archive}: member {member.name} leaves {cache_dir}"
                        )
                # The "data" filter refuses absolute paths, links leaving the
                # directory and device files (PEP 706), beside the check above.
                tar.extractall(staging, filter="data")
            unpacked = staging / pin.archive_dir
            if not (unpacked / "bin").is_dir():
                raise RuntimeError(
                    f"{pin.archive}: no {pin.archive_dir}/bin in the archive"
                )
            (unpacked / COMPLETE_MARKER).write_text(pin.sha256 + "\n")
            if target.exists():
                shutil.rmtree(target)
            unpacked.replace(target)
        finally:
            shutil.rmtree(staging, ignore_errors=True)
    print(f"qemu_gl: {target} ready ({pin.release})")
    return target


def esp_image(src: Path, out: Path, size_mib: int = 256) -> None:
    """Pack the ESP tree at `src` into a raw FAT32 disk image with an MBR at
    `out`, for a QEMU without vvfat. macOS only (hdiutil); elsewhere a GL QEMU
    is a distribution build, which attaches the directory as fat:rw:."""
    if platform.system() != "Darwin":
        raise RuntimeError("esp-image needs hdiutil (macOS)")
    out.parent.mkdir(parents=True, exist_ok=True)
    tmp = out.with_suffix(".dmg")
    if tmp.exists():
        tmp.unlink()
    subprocess.run(
        [
            "hdiutil",
            "create",
            "-quiet",
            "-fs",
            "MS-DOS FAT32",
            "-volname",
            "WASMOS",
            "-layout",
            "MBRSPUD",
            "-format",
            "UDRW",
            "-size",
            f"{size_mib}m",
            "-srcfolder",
            str(src),
            str(tmp),
        ],
        check=True,
    )
    tmp.replace(out)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("fetch")
    p.add_argument("--repository", required=True)
    p.add_argument("--release", required=True)
    p.add_argument("--sha256", required=True)
    p.add_argument("--cache-dir", type=Path, default=DEFAULT_CACHE)
    p = sub.add_parser("check")
    p.add_argument("qemu")
    p = sub.add_parser("hint")
    p.add_argument("arch")
    p.add_argument("--qemu", default="")
    p.add_argument("--builddir", default="<build-dir>")
    p.add_argument("--repository", default="")
    p.add_argument("--release", default="")
    p = sub.add_parser("esp-image")
    p.add_argument("--src", type=Path, required=True)
    p.add_argument("--out", type=Path, required=True)
    args = ap.parse_args()
    if args.cmd == "fetch":
        try:
            fetch(Pin(args.repository, args.release, args.sha256), args.cache_dir)
        except (RuntimeError, OSError) as exc:
            print(f"qemu_gl: {exc}", file=sys.stderr)
            return 1
        return 0
    if args.cmd == "check":
        return 0 if offers_gl_device(args.qemu) else 1
    if args.cmd == "hint":
        pin = Pin(args.repository, args.release, "")
        print(hint(args.arch, args.qemu, pin, args.builddir), file=sys.stderr)
        return 1
    esp_image(args.src, args.out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
