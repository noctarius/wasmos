#!/usr/bin/env python3
"""Fetch a freely redistributable Doom WAD pack and stage it for the games image.

Three sources, each PINNED by URL and SHA-256:
- "freedoom": Freedoom's release archive (https://freedoom.github.io,
  BSD-3-Clause) with freedoom1.wad (plays like The Ultimate Doom, four
  episodes) and freedoom2.wad (plays like Doom II).
- "freedm": Freedoom's freedm.wad, a deathmatch-focused IWAD.
  Both checksums are the ones Freedoom publishes in its signed
  freedoom-<version>-CHECKSUM file.
- "doom1": id Software's shareware Doom 1.9 (doom1.wad, episode 1), which its
  licence lets anyone redistribute unmodified. id no longer hosts it; Debian
  does, in non-free's doom-wad-shareware package, with the licence text. The
  package is fetched from the Debian archive, or from snapshot.debian.org's
  content-addressed copy once the archive has moved on, and the WAD in it is
  the canonical v1.9 shareware file (MD5 f0cefca49926d00903cf57551d901abe).

The archive is downloaded once into a cache directory outside the build tree
(default <repo>/.cache/doom, gitignored), so deleting a build directory does not
cost a download, and a cached archive whose checksum matches is never fetched
again. Without network access and without a valid cached archive the script
fails and says so; it never stages unverified data.

Usage: fetch_doom_wads.py --archive {doom1,freedm,freedoom} --cache-dir DIR
                         --out-dir DIR MEMBER...
Writes each named MEMBER (a WAD, or the pack's licence file) to OUT/MEMBER.

Bumping a pin: for Freedoom, take the new release's archive SHA-256 sums from
its CHECKSUM file and update FREEDOOM_VERSION with them; for doom1, the new
package's file name, SHA-256 and SHA-1 (the snapshot address) together.
"""

import argparse
import hashlib
import io
import os
import shutil
import sys
import tarfile
import tempfile
import urllib.request
import zipfile

FREEDOOM_VERSION = "0.13.0"
FREEDOOM_RELEASE = (
    f"https://github.com/freedoom/freedoom/releases/download/v{FREEDOOM_VERSION}"
)
DOOM1_DEB = "doom-wad-shareware_1.9.fixed-5_all.deb"

# Archive name -> (cache file name, URLs tried in order, SHA-256 of the
# archive, {member staged: path inside the archive}).
ARCHIVES = {
    "freedoom": (
        f"freedoom-{FREEDOOM_VERSION}.zip",
        [f"{FREEDOOM_RELEASE}/freedoom-{FREEDOOM_VERSION}.zip"],
        "3f9b264f3e3ce503b4fb7f6bdcb1f419d93c7b546f4df3e874dd878db9688f59",
        {
            name: f"freedoom-{FREEDOOM_VERSION}/{name}"
            for name in ("freedoom1.wad", "freedoom2.wad", "COPYING.txt")
        },
    ),
    "freedm": (
        f"freedm-{FREEDOOM_VERSION}.zip",
        [f"{FREEDOOM_RELEASE}/freedm-{FREEDOOM_VERSION}.zip"],
        "b420f13508ef745d7b38e83d15e55e0fc0b09d9a503c96741cddd9773d43f7c9",
        {
            name: f"freedm-{FREEDOOM_VERSION}/{name}"
            for name in ("freedm.wad", "COPYING.txt")
        },
    ),
    "doom1": (
        DOOM1_DEB,
        [
            f"https://deb.debian.org/debian/pool/non-free/d/doom-wad-shareware/{DOOM1_DEB}",
            "https://snapshot.debian.org/file/732562ea15f0a6623611bdb739a03af72d8dbaf1",
        ],
        "5802f176c0303e228095b5312def53de602781cf4c53e79842257484a0d9e938",
        {
            "doom1.wad": "./usr/share/games/doom/doom1.wad",
            "DOOM1-LICENSE.txt": "./usr/share/doc/doom-wad-shareware/copyright",
        },
    ),
}


def sha256_of(path):
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def download(url, cache_dir, pinned):
    """Download `url` into a temporary file in the cache directory and return
    its path once the checksum matches; None when the fetch fails. A mismatch
    is fatal: it means the source changed, not that it was unreachable."""
    print(f"fetch_doom_wads: downloading {url}", file=sys.stderr)
    fd, partial = tempfile.mkstemp(dir=cache_dir, suffix=".part")
    try:
        with os.fdopen(fd, "wb") as out, urllib.request.urlopen(
            url, timeout=120
        ) as response:
            shutil.copyfileobj(response, out)
    except OSError as err:
        print(f"fetch_doom_wads: {url}: {err}", file=sys.stderr)
        os.unlink(partial)
        return None
    got = sha256_of(partial)
    if got != pinned:
        os.unlink(partial)
        raise SystemExit(
            f"fetch_doom_wads: checksum mismatch for {url}: got {got}, pinned {pinned}"
        )
    return partial


def cached_archive(name, cache_dir):
    """The verified archive in the cache, downloading it first when absent or
    corrupt. A download is renamed into place only once its checksum matches,
    so an interrupted fetch never leaves a plausible-looking archive behind."""
    file_name, urls, pinned, _ = ARCHIVES[name]
    os.makedirs(cache_dir, exist_ok=True)
    archive = os.path.join(cache_dir, file_name)
    if os.path.exists(archive) and sha256_of(archive) == pinned:
        return archive
    for url in urls:
        partial = download(url, cache_dir, pinned)
        if partial:
            os.replace(partial, archive)
            return archive
    raise SystemExit(
        f"fetch_doom_wads: cannot fetch {file_name} from any source and no "
        f"verified copy is cached at {archive}"
    )


def deb_data(path):
    """The data.tar member of a .deb (an ar archive), as an open tarfile."""
    with open(path, "rb") as handle:
        blob = handle.read()
    if blob[:8] != b"!<arch>\n":
        raise SystemExit(f"fetch_doom_wads: {path} is not a .deb")
    off = 8
    while off + 60 <= len(blob):
        name = blob[off : off + 16].decode("ascii").strip().rstrip("/")
        size = int(blob[off + 48 : off + 58])
        off += 60
        if name.startswith("data.tar"):
            return tarfile.open(fileobj=io.BytesIO(blob[off : off + size]))
        off += size + (size & 1)
    raise SystemExit(f"fetch_doom_wads: {path} has no data.tar")


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--archive", required=True, choices=sorted(ARCHIVES))
    parser.add_argument("--cache-dir", required=True)
    parser.add_argument("--out-dir", required=True)
    parser.add_argument("members", nargs="+")
    args = parser.parse_args()

    paths = ARCHIVES[args.archive][3]
    unknown = [m for m in args.members if m not in paths]
    if unknown:
        raise SystemExit(f"fetch_doom_wads: {args.archive} has no {unknown}")
    archive = cached_archive(args.archive, args.cache_dir)
    os.makedirs(args.out_dir, exist_ok=True)
    if archive.endswith(".deb"):
        container = deb_data(archive)
        opener = lambda inner: container.extractfile(inner)  # noqa: E731
    else:
        container = zipfile.ZipFile(archive)
        opener = container.open
    # Each member is written under a temporary name of its own and renamed into
    # place, so a reader never sees a partial file and two runs staging into the
    # same directory (two builds of one tree) cannot rename each other's file.
    with container:
        for member in args.members:
            dest = os.path.join(args.out_dir, member)
            fd, partial = tempfile.mkstemp(
                dir=args.out_dir, prefix=f".{member}.", suffix=".part"
            )
            try:
                with opener(paths[member]) as src, os.fdopen(fd, "wb") as out:
                    shutil.copyfileobj(src, out)
                os.chmod(partial, 0o644)
                os.replace(partial, dest)
            finally:
                if os.path.exists(partial):
                    os.unlink(partial)
    return 0


if __name__ == "__main__":
    sys.exit(main())
