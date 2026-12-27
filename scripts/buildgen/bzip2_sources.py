"""bzip2 (libs/bzip2, a subtree of sourceware.org's bzip2.git at tag
bzip2-1.0.8, vendored unmodified) as libbz2.wlp builds it: libbzip2's
compressor and decompressor, compiled from an explicit source list instead of
running upstream's Makefile.

- Library sources only: blocksort.c, huffman.c, crctable.c, randtable.c,
  compress.c, decompress.c and bzlib.c. Not bzip2.c or bzip2recover.c (the
  programs), nor the test programs (dlltest.c, mk251.c, spewG.c, unzcrash.c).
- BZ_NO_STDIO: bzlib.c's BZFILE layer (BZ2_bzReadOpen, BZ2_bzRead,
  BZ2_bzWriteOpen, BZ2_bzopen, BZ2_bzdopen, ...) is not built, because
  BZ2_bzdopen calls fdopen, which WASMOS libc does not have (TODO(#1174) in
  wasmos/libbz2.h). The library supplies bz_internal_error, which libbzip2
  then calls on an internal assertion failure (src/libbz2/libbz2.c).
- No assembly, threads or CPU-specific paths exist in libbzip2; the build
  is plain C.

bzlib.h is the public header the SDK stages; the library exports exactly the
functions of EXPORTS from it (BZ_NO_STDIO leaves no others)."""

from pathlib import Path

DIR = "libs/bzip2"

SOURCES = [
    "blocksort.c",
    "huffman.c",
    "crctable.c",
    "randtable.c",
    "compress.c",
    "decompress.c",
    "bzlib.c",
]

DEFINES = ["-DBZ_NO_STDIO"]

# The functions of bzlib.h that a BZ_NO_STDIO build defines: libbz2.wlp
# exports these and no libbzip2 internal (BZ2_blockSort, BZ2_decompress,
# BZ2_crc32Table, ...).
EXPORTS = [
    "BZ2_bzCompressInit",
    "BZ2_bzCompress",
    "BZ2_bzCompressEnd",
    "BZ2_bzDecompressInit",
    "BZ2_bzDecompress",
    "BZ2_bzDecompressEnd",
    "BZ2_bzBuffToBuffCompress",
    "BZ2_bzBuffToBuffDecompress",
    "BZ2_bzlibVersion",
]


def sources(root):
    """libbzip2's C sources."""
    return [Path(root) / DIR / s for s in SOURCES]


def public_headers(root):
    """The bzip2 header the SDK stages: the API libbz2.wlp exports."""
    return [Path(root) / DIR / "bzlib.h"]


def include(root):
    """The include flag of bzlib.h."""
    return [f"-I{Path(root) / DIR}"]
