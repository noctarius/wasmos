#!/usr/bin/env python3
"""Fetch the pinned General MIDI SoundFont the midi service plays with.

Each font is PINNED by URL and SHA-256 and comes with its license file. Both
are downloaded once into a cache directory outside the build tree (default
<repo>/.cache/soundfonts, gitignored), so deleting a build directory does not
cost a download, and a cached file whose checksum matches is never fetched
again. Without network access and without a valid cached copy the script
fails and says so; it never stages an unverified font.

The build runs it for the font WASMOS_MIDI_SOUNDFONT_* selects
(scripts/system/BUILD.py) and installs the result as
/wasmos/system/sounds/gm.sf2, with the license beside it as gm.sf2.license
(docs/architecture/39-audio.md, "Music").

Sources:
  generaluser  GeneralUser GS v2.0.3 by S. Christian Collins, from the
               author's own GitHub repository at a fixed commit. Its license
               asks that his website's download links not be hot-linked; the
               repository is his published source.
  timgm6mb     TimGM6mb 1.3 (GPL-2), Debian's upstream tarball through
               snapshot.debian.org, which serves every file it ever archived
               at a permanent URL; the license is Debian's copyright file.
  fluidr3      FluidR3_GM 3.1 (MIT), likewise from snapshot.debian.org.

Usage: fetch_soundfont.py --font NAME --cache-dir DIR --out FILE --license-out FILE

Bumping a pin: download the new file, then update its URL and SHA-256
together.
"""

import argparse
import hashlib
import os
import sys
import tarfile
import tempfile
import urllib.request

GENERALUSER_COMMIT = "684543d5e5efaef08d02be50dcda8d552478fa60"
GENERALUSER_RAW = (
    f"https://raw.githubusercontent.com/mrbumpy409/GeneralUser-GS/{GENERALUSER_COMMIT}"
)

# name -> {artifact: (url, sha256)}, and where the font and its license are:
# (artifact, tar member or None for the artifact itself).
FONTS = {
    "generaluser": {
        "artifacts": {
            "GeneralUser-GS-v2.0.3.sf2": (
                f"{GENERALUSER_RAW}/GeneralUser-GS.sf2",
                "9575028c7a1f589f5770fccc8cff2734566af40cd26ed836944e9a5152688cfe",
            ),
            "GeneralUser-GS-v2.0.3-LICENSE.txt": (
                f"{GENERALUSER_RAW}/documentation/LICENSE.txt",
                "7b32efefdf95ce38a043799f0659853ddc00fbaa14d8c50f0aca16b9b8b405be",
            ),
        },
        "font": ("GeneralUser-GS-v2.0.3.sf2", None),
        "license": ("GeneralUser-GS-v2.0.3-LICENSE.txt", None),
    },
    "timgm6mb": {
        "artifacts": {
            "timgm6mb-soundfont_1.3.orig.tar.gz": (
                "https://snapshot.debian.org/file/2ba5e0070863970055c74d5a8ed84538e14f6124",
                "af8f3a00e416dfb262bcaa904a1c84df04a51b72bbc1313aed012bc754bdf99b",
            ),
            "timgm6mb-soundfont_1.3-5.debian.tar.xz": (
                "https://snapshot.debian.org/file/0ba1b23dc4679a2d758644c4430b01b929c7120f",
                "993893c5b6265a3f7972a38d055d450d08873d097a2a2c41b010bd1858cc068c",
            ),
        },
        "font": (
            "timgm6mb-soundfont_1.3.orig.tar.gz",
            "timgm6mb-soundfont_1.3/TimGM6mb.sf2",
        ),
        "license": ("timgm6mb-soundfont_1.3-5.debian.tar.xz", "debian/copyright"),
    },
    "fluidr3": {
        "artifacts": {
            "fluid-soundfont_3.1.orig.tar.gz": (
                "https://snapshot.debian.org/file/433118a6776867176ae710d1e3370540be30be0a",
                "2621acaa1c78e4abdb24bdd163230cc577e61276936d6aa6e3180582142f0343",
            ),
        },
        "font": (
            "fluid-soundfont_3.1.orig.tar.gz",
            "fluid-soundfont-3.1/FluidR3_GM.sf2",
        ),
        "license": ("fluid-soundfont_3.1.orig.tar.gz", "fluid-soundfont-3.1/COPYING"),
    },
}


def sha256_file(path: str) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def write_atomic(path: str, data: bytes):
    """Write `path` through a temporary file in its directory, so a reader never
    sees a partial file."""
    directory = os.path.dirname(os.path.abspath(path))
    os.makedirs(directory, exist_ok=True)
    fd, tmp = tempfile.mkstemp(dir=directory, prefix=".soundfont-")
    try:
        with os.fdopen(fd, "wb") as f:
            f.write(data)
        # mkstemp creates the file 0600; the font is public data.
        os.chmod(tmp, 0o644)
        os.replace(tmp, path)
    except BaseException:
        os.unlink(tmp)
        raise


def cached_artifact(cache_dir: str, name: str, url: str, want: str) -> str:
    """The path of the verified artifact: the cached copy when its checksum
    matches, else a fresh download that is verified before it is cached."""
    cached = os.path.join(cache_dir, name)
    if os.path.isfile(cached):
        if sha256_file(cached) == want:
            return cached
        print(
            f"fetch_soundfont: cached {cached} fails its checksum, refetching",
            file=sys.stderr,
        )
    print(f"fetch_soundfont: downloading {url}", file=sys.stderr)
    try:
        with urllib.request.urlopen(url, timeout=300) as response:
            data = response.read()
    except OSError as exc:
        raise SystemExit(
            f"fetch_soundfont: cannot download {url} ({exc}) and no valid cached "
            f"copy at {cached}; choose WASMOS_MIDI_SOUNDFONT_NONE for an offline build"
        )
    got = hashlib.sha256(data).hexdigest()
    if got != want:
        raise SystemExit(
            f"fetch_soundfont: SHA-256 mismatch for {url}\n"
            f"  expected: {want}\n  got:      {got}\n"
            "  refusing to stage an unverified file"
        )
    write_atomic(cached, data)
    return cached


def extract(path: str, member) -> bytes:
    if member is None:
        with open(path, "rb") as f:
            return f.read()
    with tarfile.open(path) as tar:
        f = tar.extractfile(member)
        if f is None:
            raise SystemExit(f"fetch_soundfont: {path} holds no file {member}")
        return f.read()


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--font", required=True, choices=sorted(FONTS))
    ap.add_argument("--cache-dir", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--license-out", required=True)
    args = ap.parse_args()
    font = FONTS[args.font]
    paths = {
        name: cached_artifact(args.cache_dir, name, url, want)
        for name, (url, want) in font["artifacts"].items()
    }
    data = extract(paths[font["font"][0]], font["font"][1])
    if data[:4] != b"RIFF" or data[8:12] != b"sfbk":
        raise SystemExit(f"fetch_soundfont: {args.font} is not a SoundFont 2 file")
    write_atomic(args.out, data)
    write_atomic(
        args.license_out, extract(paths[font["license"][0]], font["license"][1])
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
