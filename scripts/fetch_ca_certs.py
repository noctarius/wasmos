#!/usr/bin/env python3
"""Fetch the pinned CA trust bundle that net-stack loads for TLS verification.

The bundle is curl.se's dated extract of the Mozilla CA store, PINNED by URL and
SHA-256. A dated file on curl.se never changes, and the checksum guards it.

The bundle is downloaded once into a cache directory outside the build tree
(default <repo>/.cache/ca-certs, gitignored), so deleting a build directory does
not cost a download, and a cached bundle whose checksum matches is never fetched
again. Without network access and without a valid cached bundle the script fails
and says so; it never stages an unverified bundle.

The build runs it when WASMOS_TLS_CA_BUNDLE_FETCH is set (scripts/system/BUILD.py)
and installs the result as /wasmos/system/net/certificates/ca-certs.pem, the path
net-stack reads (src/services/net_stack/net_stack.c, NET_STACK_CA_PATH).

Usage: fetch_ca_certs.py --cache-dir DIR --out FILE

Bumping the pin: pick a newer dated file from https://curl.se/docs/caextract.html,
download it, and update BUNDLE_DATE and BUNDLE_SHA256 together.
"""

import argparse
import hashlib
import os
import sys
import tempfile
import urllib.request

BUNDLE_DATE = "2026-07-16"
BUNDLE_NAME = f"cacert-{BUNDLE_DATE}.pem"
BUNDLE_URL = f"https://curl.se/ca/{BUNDLE_NAME}"
BUNDLE_SHA256 = "3ff344e30b9b1ed2971044eabb438a08f2e2245ddb5f8ab1a3ad8b63ab4eaf91"


def sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def write_atomic(path: str, data: bytes):
    """Write `path` through a temporary file in its directory, so a reader never
    sees a partial bundle."""
    directory = os.path.dirname(os.path.abspath(path))
    os.makedirs(directory, exist_ok=True)
    fd, tmp = tempfile.mkstemp(dir=directory, prefix=".ca-certs-")
    try:
        with os.fdopen(fd, "wb") as f:
            f.write(data)
        # mkstemp creates the file 0600; the bundle is public data.
        os.chmod(tmp, 0o644)
        os.replace(tmp, path)
    except BaseException:
        os.unlink(tmp)
        raise


def cached_bundle(cache_dir: str) -> bytes:
    """The verified bundle: the cached copy when its checksum matches, else a
    fresh download that is verified before it is cached."""
    cached = os.path.join(cache_dir, BUNDLE_NAME)
    if os.path.isfile(cached):
        with open(cached, "rb") as f:
            data = f.read()
        if sha256(data) == BUNDLE_SHA256:
            return data
        print(
            f"fetch_ca_certs: cached {cached} fails its checksum, refetching",
            file=sys.stderr,
        )
    print(f"fetch_ca_certs: downloading {BUNDLE_URL}", file=sys.stderr)
    try:
        with urllib.request.urlopen(BUNDLE_URL, timeout=60) as response:
            data = response.read()
    except OSError as exc:
        raise SystemExit(
            f"fetch_ca_certs: cannot download {BUNDLE_URL} ({exc}) and no valid "
            f"cached copy at {cached}; turn WASMOS_TLS_CA_BUNDLE_FETCH off for an "
            "offline build"
        )
    got = sha256(data)
    if got != BUNDLE_SHA256:
        raise SystemExit(
            f"fetch_ca_certs: SHA-256 mismatch for {BUNDLE_URL}\n"
            f"  expected: {BUNDLE_SHA256}\n  got:      {got}\n"
            "  refusing to stage an unverified CA bundle"
        )
    write_atomic(cached, data)
    return data


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--cache-dir", required=True)
    ap.add_argument("--out", required=True)
    args = ap.parse_args()
    data = cached_bundle(args.cache_dir)
    write_atomic(args.out, data)
    return 0


if __name__ == "__main__":
    sys.exit(main())
