#!/usr/bin/env python3
"""Fetch the Freedoom game data and stage it for the games disk image.

Freedoom (https://freedoom.github.io, BSD-3-Clause) is the complete, freely
redistributable game data for Doom engines: freedoom1.wad plays like The
Ultimate Doom (four episodes), freedoom2.wad like Doom II. The release archive
is PINNED by URL and SHA-256, the checksum Freedoom publishes in its signed
freedoom-<version>-CHECKSUM file.

The archive is downloaded once into a cache directory outside the build tree
(default <repo>/.cache/doom, gitignored), so deleting a build directory does not
cost a download, and a cached archive whose checksum matches is never fetched
again. Without network access and without a valid cached archive the script
fails and says so; it never stages unverified data.

Usage: fetch_freedoom.py --cache-dir DIR --out-dir DIR
Writes OUT/freedoom1.wad, OUT/freedoom2.wad and OUT/COPYING.txt.

Bumping the pin: take the new release's archive URL and its SHA-256 from the
release's CHECKSUM file and update FREEDOOM_URL and FREEDOOM_SHA256 together.
"""

import argparse
import hashlib
import os
import shutil
import sys
import tempfile
import urllib.request
import zipfile

FREEDOOM_VERSION = "0.13.0"
FREEDOOM_URL = (
    "https://github.com/freedoom/freedoom/releases/download/"
    f"v{FREEDOOM_VERSION}/freedoom-{FREEDOOM_VERSION}.zip"
)
FREEDOOM_SHA256 = "3f9b264f3e3ce503b4fb7f6bdcb1f419d93c7b546f4df3e874dd878db9688f59"
# Archive members staged, by their name inside the release directory.
MEMBERS = ("freedoom1.wad", "freedoom2.wad", "COPYING.txt")


def sha256_of(path):
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def cached_archive(cache_dir):
    """The verified archive in the cache, downloading it first when absent or
    corrupt. The download lands in a temporary file and is renamed into place
    only once its checksum matches, so an interrupted fetch never leaves a
    plausible-looking archive behind."""
    os.makedirs(cache_dir, exist_ok=True)
    archive = os.path.join(cache_dir, f"freedoom-{FREEDOOM_VERSION}.zip")
    if os.path.exists(archive) and sha256_of(archive) == FREEDOOM_SHA256:
        return archive
    print(f"fetch_freedoom: downloading {FREEDOOM_URL}", file=sys.stderr)
    fd, partial = tempfile.mkstemp(dir=cache_dir, suffix=".part")
    try:
        with os.fdopen(fd, "wb") as out, urllib.request.urlopen(
            FREEDOOM_URL, timeout=120
        ) as response:
            shutil.copyfileobj(response, out)
        got = sha256_of(partial)
        if got != FREEDOOM_SHA256:
            raise SystemExit(
                f"fetch_freedoom: checksum mismatch for {FREEDOOM_URL}: "
                f"got {got}, pinned {FREEDOOM_SHA256}"
            )
        os.replace(partial, archive)
    except OSError as err:
        raise SystemExit(
            f"fetch_freedoom: cannot fetch {FREEDOOM_URL} ({err}) and no verified "
            f"copy is cached at {archive}"
        )
    finally:
        if os.path.exists(partial):
            os.unlink(partial)
    return archive


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--cache-dir", required=True)
    parser.add_argument("--out-dir", required=True)
    args = parser.parse_args()

    archive = cached_archive(args.cache_dir)
    os.makedirs(args.out_dir, exist_ok=True)
    prefix = f"freedoom-{FREEDOOM_VERSION}/"
    with zipfile.ZipFile(archive) as zf:
        for member in MEMBERS:
            dest = os.path.join(args.out_dir, member)
            with zf.open(prefix + member) as src, open(dest + ".part", "wb") as out:
                shutil.copyfileobj(src, out)
            os.replace(dest + ".part", dest)
    return 0


if __name__ == "__main__":
    sys.exit(main())
