#!/usr/bin/env python3
"""Run warp_aot through a content-addressed cache of its two outputs.

Usage: warp_aot_cached.py <warp_aot> [flag...] <in.wasm> <out.warpbin>

The arguments are warp_aot's own command line. warp_aot writes <out.warpbin>
and beside it <out.warpbin>.abi, the host-call table tag and the CPU features
the code requires; both are a function of the module's bytes, the flags, and
the compiler. The cache key is the SHA-256 of exactly those:

  - the bytes of <in.wasm>;
  - every argument between the tool and the two paths, in order
    (--link-set-member, --cpu-features <list> -- the CPU feature set the code
    may use, so an LSE and a baseline binary of one module are two entries --
    and any flag warp_aot gains);
  - the bytes of the warp_aot binary, which carry its target architecture, its
    code generator and the host-call table it compiles against
    (WASMOS_HOSTCALL_ABI_TAG).

The tool's path and the two file paths are not part of the key: no output
depends on them.

An entry is the pair <key>.warpbin and <key>.warpbin.abi in the cache
directory. A hit copies both to the output paths and runs nothing. A miss runs
warp_aot and stores both outputs. Every file, in the cache and in the build
directory, is written to a temporary name in its own directory and renamed
into place, so parallel jobs, build directories and worktrees that share one
cache directory never read a partial file; two writers of one key rename
identical bytes. The .warpbin is stored last and an entry counts only when both
files exist. A cache that cannot be read or written costs the compile and never
fails the build.

Environment:
  WASMOS_AOT_CACHE_DIR       the cache directory (default .cache/warp_aot in
                             the checkout's main working tree, shared by its
                             linked worktrees; gitignored). Set to the empty string, the cache is
                             off and warp_aot runs every time.
  WASMOS_AOT_CACHE_MAX_AGE_DAYS
                             entries unused for this many days are deleted
                             (default 30; 0 keeps everything). A hit renews its
                             entry. The sweep runs at most once a day, on a miss.
  WASMOS_AOT_CACHE_VERBOSE   set to 1, each run prints "hit" or "miss" and the
                             output name on standard error.

Deleting the cache directory at any time is safe.
"""

import hashlib
import os
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

# toolchains is imported as a top-level module from scripts/buildgen, the form
# buildgen.py and qemu_test_framework.py use: once buildgen.py is imported as
# `buildgen`, that name is a module and `buildgen.toolchains` no longer resolves.
sys.path.insert(0, str(Path(__file__).resolve().parent / "buildgen"))
from toolchains import checkout_root  # noqa: E402

REPO_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_MAX_AGE_DAYS = 30

# Bumped when the key's composition or the entry layout changes, so entries of
# another layout are never read.
KEY_VERSION = b"wasmos-warp-aot-cache-v1"

# The sidecar warp_aot writes beside its output (src/tools/warp_aot/warp_aot.cpp).
ABI_SUFFIX = ".abi"
# Prefix of every temporary file; no entry name starts with a dot.
TMP_PREFIX = ".tmp-"
# The file whose mtime is the time of the last sweep.
SWEEP_STAMP = ".swept"
SWEEP_INTERVAL_S = 24 * 60 * 60


def file_digest(path) -> bytes:
    digest = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            digest.update(chunk)
    return digest.digest()


def cache_key(tool, flags, wasm) -> str:
    """The entry name for compiling `wasm` with `tool` and `flags`. Each flag
    is length-prefixed, so no two flag lists hash the same bytes."""
    digest = hashlib.sha256()
    digest.update(KEY_VERSION)
    digest.update(file_digest(tool))
    digest.update(len(flags).to_bytes(4, "little"))
    for flag in flags:
        raw = os.fsencode(flag)
        digest.update(len(raw).to_bytes(4, "little"))
        digest.update(raw)
    digest.update(file_digest(wasm))
    return digest.hexdigest()


def copy_atomic(src, dst):
    """Copy `src` to `dst` through a temporary file in dst's directory: `dst`
    is either absent, its previous content, or the complete copy."""
    dst = Path(dst)
    fd, tmp = tempfile.mkstemp(dir=dst.parent, prefix=TMP_PREFIX)
    try:
        with os.fdopen(fd, "wb") as out, open(src, "rb") as f:
            shutil.copyfileobj(f, out)
        # mkstemp creates the file 0600; build outputs are ordinary files.
        os.chmod(tmp, 0o644)
        os.replace(tmp, dst)
    except BaseException:
        try:
            os.unlink(tmp)
        except OSError:
            pass
        raise


def default_cache_dir(srcdir=REPO_ROOT) -> Path:
    """`.cache/warp_aot` in the main working tree of the checkout `srcdir`
    belongs to, so every linked worktree shares one cache, as with the
    compiler cache (toolchains.checkout_root)."""
    return checkout_root(Path(srcdir)) / ".cache" / "warp_aot"


def cache_dir_from_env(environ=None):
    """The cache directory, or None when WASMOS_AOT_CACHE_DIR is set empty."""
    environ = os.environ if environ is None else environ
    value = environ.get("WASMOS_AOT_CACHE_DIR")
    if value is None:
        return default_cache_dir()
    return Path(value) if value else None


def max_age_from_env(environ=None) -> float:
    """The age limit in seconds; 0 for none. A value that is no number is the
    default."""
    environ = os.environ if environ is None else environ
    try:
        days = float(environ.get("WASMOS_AOT_CACHE_MAX_AGE_DAYS", ""))
    except ValueError:
        days = DEFAULT_MAX_AGE_DAYS
    return max(days, 0.0) * 24 * 60 * 60


def entry_paths(cache_dir, key):
    warpbin = Path(cache_dir) / f"{key}.warpbin"
    return warpbin, Path(f"{warpbin}{ABI_SUFFIX}")


def lookup(cache_dir, key, out) -> bool:
    """Copy the entry `key` to `out` and `out`.abi. False when the entry is
    absent, incomplete or unreadable. A hit sets the entry's mtime, the time
    sweep() measures its age from."""
    warpbin, abi = entry_paths(cache_dir, key)
    try:
        if not (warpbin.is_file() and abi.is_file()):
            return False
        copy_atomic(abi, f"{out}{ABI_SUFFIX}")
        copy_atomic(warpbin, out)
        os.utime(abi)
        os.utime(warpbin)
    except OSError:
        return False
    return True


def store(cache_dir, key, out):
    """Store `out` and `out`.abi as the entry `key`. The .warpbin is renamed
    into place last."""
    warpbin, abi = entry_paths(cache_dir, key)
    os.makedirs(cache_dir, exist_ok=True)
    copy_atomic(f"{out}{ABI_SUFFIX}", abi)
    copy_atomic(out, warpbin)


def sweep(cache_dir, max_age_s, now=None):
    """Delete every file in the cache directory not written or hit for
    `max_age_s` seconds, abandoned temporary files included. Runs at most once
    per SWEEP_INTERVAL_S across all users of the directory (the stamp's mtime);
    two sweeps racing delete the same files."""
    if max_age_s <= 0:
        return
    now = time.time() if now is None else now
    stamp = Path(cache_dir) / SWEEP_STAMP
    try:
        if now - stamp.stat().st_mtime < SWEEP_INTERVAL_S:
            return
    except OSError:
        pass
    stamp.touch()
    os.utime(stamp, (now, now))
    with os.scandir(cache_dir) as entries:
        for entry in entries:
            if entry.name == SWEEP_STAMP:
                continue
            try:
                if now - entry.stat().st_mtime > max_age_s:
                    os.unlink(entry.path)
            except OSError:
                pass


def run(argv, environ=None) -> int:
    """`argv` is the warp_aot command line, tool first. Returns the exit status
    of the build step."""
    if len(argv) < 3:
        print(__doc__.split("\n\n")[1], file=sys.stderr)
        return 2
    tool, flags, wasm, out = argv[0], argv[1:-2], argv[-2], argv[-1]
    environ = os.environ if environ is None else environ
    verbose = environ.get("WASMOS_AOT_CACHE_VERBOSE") == "1"
    cache_dir = cache_dir_from_env(environ)
    key = None
    if cache_dir is not None:
        try:
            key = cache_key(tool, flags, wasm)
        except OSError:
            # warp_aot reports an unreadable input itself.
            key = None
    if key is not None and lookup(cache_dir, key, out):
        if verbose:
            print(f"warp_aot_cached: hit {out}", file=sys.stderr)
        return 0
    rc = subprocess.run(argv).returncode
    if rc != 0:
        # A signal's negative status is no exit status.
        return rc if rc > 0 else 1
    if verbose:
        print(f"warp_aot_cached: miss {out}", file=sys.stderr)
    if key is not None:
        try:
            store(cache_dir, key, out)
            sweep(cache_dir, max_age_from_env(environ))
        except OSError as exc:
            print(
                f"warp_aot_cached: {out} is not cached ({exc})",
                file=sys.stderr,
            )
    return 0


if __name__ == "__main__":
    sys.exit(run(sys.argv[1:]))
