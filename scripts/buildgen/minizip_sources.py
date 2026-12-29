"""minizip-ng (libs/minizip-ng, a subtree of github.com/zlib-ng/minizip-ng at
tag 4.2.2, commit 7b2387161c542fa9f427352dcdef76097d0d692b, vendored
unmodified) as libcompress.wlp builds it: the zip reader and writer,
compiled from an explicit source list instead of running upstream's CMake
(MZ_FETCH_LIBS is moot: nothing is fetched or found).

- Compiled: mz_zip.c (the archive format, ZIP64 included), mz_strm.c (the
  stream interface and the raw stream of stored entries), mz_strm_mem.c
  (the memory streams mz_zip.c keeps its central directory and file info
  in) and mz_crypt.c, for mz_crypt_crc32_update alone, over zlib's crc32
  (HAVE_ZLIB, ZLIB_COMPAT: libz.wlp is zlib-ng in zlib-compat mode).
- Not compiled, and supplied by src/libcompress instead:
  - the codec streams mz_zip.c creates by name -- mz_stream_zlib_create
    (method 8), mz_stream_bzip_create (12), mz_stream_lzma_create (14, 95)
    and mz_stream_zstd_create (93) -- whose upstream files (mz_strm_zlib.c,
    mz_strm_bzip.c, mz_strm_lzma.c, mz_strm_zstd.c) would call the codecs'
    own APIs with upstream's limits (a zstd window up to 2^27, liblzma with
    no memory limit). src/libcompress/zip_codec.c implements them over the
    decoder libcompress's stream API uses, so a zip entry decodes under the
    same memory limit as a stream;
  - mz_os_is_dir_separator, the one platform function mz_zip.c calls:
    mz_os.c, mz_os_posix.c and mz_strm_os_posix.c need dirent.h, errno.h,
    fdopen, fseeko and utime, which WASMOS libc does not have, and
    libcompress reads and writes archive files through stdio itself
    (src/libcompress/zip.c).
- Off: PPMd, WinZip AES, PKWARE encryption, OpenSSL, libbsd, iconv, ICU,
  libcomp, the compat layer (mz_compat.c), the split and buffered streams
  and mz_zip_rw.c's reader and writer. MZ_ZIP_NO_ENCRYPTION makes every
  password a refusal; libcompress refuses encrypted entries before
  minizip-ng sees them.

The codec set follows the codec libraries' switches (defines): HAVE_BZIP2,
HAVE_LZMA and HAVE_ZSTD turn methods 12, 14 and 95, and 93 on in mz_zip.c and
in libcompress; deflate (HAVE_ZLIB) is always on. src/libcompress/config
holds mz_config.h, which upstream's CMake would generate."""

from pathlib import Path

DIR = "libs/minizip-ng"

SOURCES = [
    "mz_zip.c",
    "mz_strm.c",
    "mz_strm_mem.c",
    "mz_crypt.c",
]

# _GNU_SOURCE: a host build of mz_zip.c calls localtime_r, which glibc hides
# under -std=c11; WASMOS libc declares it unconditionally.
BASE_DEFINES = [
    "-DHAVE_ZLIB",
    "-DZLIB_COMPAT",
    "-DMZ_ZIP_NO_ENCRYPTION",
    "-D_GNU_SOURCE=1",
]

# The method define of each codec library switch.
CODEC_DEFINES = {
    "WASMOS_LIB_ZSTD": "-DHAVE_ZSTD",
    "WASMOS_LIB_BZIP2": "-DHAVE_BZIP2",
    "WASMOS_LIB_LZMA": "-DHAVE_LZMA",
}


def defines(cfg=None):
    """The defines of a build whose codec switches `cfg` holds (a mapping of
    Kconfig symbols); every codec when `cfg` is None, as the host suites
    build it."""
    out = list(BASE_DEFINES)
    for symbol, define in CODEC_DEFINES.items():
        if cfg is None or cfg.get(symbol, False):
            out.append(define)
    return out


def sources(root):
    """minizip-ng's C sources libcompress compiles."""
    return [Path(root) / DIR / s for s in SOURCES]


def include(root):
    """minizip-ng's headers and src/libcompress/config's mz_config.h."""
    return [f"-I{Path(root) / DIR}", f"-I{Path(root) / 'src/libcompress/config'}"]
