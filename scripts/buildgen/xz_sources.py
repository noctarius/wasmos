"""liblzma (libs/xz, a subtree of github.com/tukaani-project/xz at the signed
tag v5.8.5, vendored unmodified) as liblzma.wlp builds it, compiled from an
explicit source list. Autotools and CMake never run and no config.h is
generated: the configuration is DEFINES below (CVE-2024-3094: the 5.6.0 and
5.6.1 backdoor entered through release-tarball build scripts and binary
files under tests/files, so nothing of the build system and nothing under
tests/ is in any build edge).

- No threads: MYTHREAD_* stays undefined, so neither
  common/stream_encoder_mt.c, common/stream_decoder_mt.c nor
  common/outqueue.c is built; lzma_stream_encoder_mt,
  lzma_stream_encoder_mt_memusage and lzma_stream_decoder_mt, which lzma.h
  declares, are not defined, as in upstream's --disable-threads build.
- No assembly and no CPU-specific code: check/crc32_x86.S and
  check/crc64_x86.S are not built, and none of HAVE_USABLE_CLMUL,
  HAVE_ARM64_CRC32, HAVE_LOONGARCH_CRC32 or HAVE_CRC_X86_ASM is defined, so
  the CRCs are the table-driven C code (crc32_fast.c, crc64_fast.c without
  their CLMUL paths). TUKLIB_FAST_UNALIGNED_ACCESS stays undefined.
- Integrity checks: CRC32, CRC64 and liblzma's own SHA-256 (check/sha256.c).
- Filters, encoders and decoders both: LZMA1 (with the .lzma format of
  lzma_alone_* and MicroLZMA), LZMA2, delta, and the BCJ filters (x86,
  PowerPC, IA-64, ARM, ARM-Thumb, ARM64, SPARC, RISC-V), which decode .xz
  files of executables. The lzip decoder is built (lzma_lzip_decoder).
- Every match finder (hc3, hc4, bt2, bt3, bt4): the presets use hc4 and bt4,
  lzma_lzma_preset's options name any of them.
- NDEBUG, as upstream's release configuration; liblzma's API is marked
  with default visibility (HAVE_VISIBILITY) and the rest compiles hidden.
- src/common/tuklib_physmem.c, tuklib_cpucores.c and tuklib_cgroup.c find
  no operating-system method on WASMOS, so lzma_physmem and lzma_cputhreads
  answer 0 ("unknown").

liblzma's public headers are src/liblzma/api: lzma.h and its lzma/
subheaders, which the SDK stages as <lzma.h> and <lzma/*.h>."""

from pathlib import Path

DIR = "libs/xz/src"

SOURCES = [
    "common/tuklib_physmem.c",
    "common/tuklib_cpucores.c",
    "common/tuklib_cgroup.c",
    "liblzma/common/common.c",
    "liblzma/common/block_util.c",
    "liblzma/common/easy_preset.c",
    "liblzma/common/filter_common.c",
    "liblzma/common/hardware_cputhreads.c",
    "liblzma/common/hardware_physmem.c",
    "liblzma/common/index.c",
    "liblzma/common/stream_flags_common.c",
    "liblzma/common/string_conversion.c",
    "liblzma/common/vli_size.c",
    # encoders
    "liblzma/common/alone_encoder.c",
    "liblzma/common/block_buffer_encoder.c",
    "liblzma/common/block_encoder.c",
    "liblzma/common/block_header_encoder.c",
    "liblzma/common/easy_buffer_encoder.c",
    "liblzma/common/easy_encoder.c",
    "liblzma/common/easy_encoder_memusage.c",
    "liblzma/common/filter_buffer_encoder.c",
    "liblzma/common/filter_encoder.c",
    "liblzma/common/filter_flags_encoder.c",
    "liblzma/common/index_encoder.c",
    "liblzma/common/stream_buffer_encoder.c",
    "liblzma/common/stream_encoder.c",
    "liblzma/common/stream_flags_encoder.c",
    "liblzma/common/vli_encoder.c",
    "liblzma/common/microlzma_encoder.c",
    # decoders
    "liblzma/common/alone_decoder.c",
    "liblzma/common/auto_decoder.c",
    "liblzma/common/block_buffer_decoder.c",
    "liblzma/common/block_decoder.c",
    "liblzma/common/block_header_decoder.c",
    "liblzma/common/easy_decoder_memusage.c",
    "liblzma/common/file_info.c",
    "liblzma/common/filter_buffer_decoder.c",
    "liblzma/common/filter_decoder.c",
    "liblzma/common/filter_flags_decoder.c",
    "liblzma/common/index_decoder.c",
    "liblzma/common/index_hash.c",
    "liblzma/common/stream_buffer_decoder.c",
    "liblzma/common/stream_decoder.c",
    "liblzma/common/stream_flags_decoder.c",
    "liblzma/common/vli_decoder.c",
    "liblzma/common/microlzma_decoder.c",
    "liblzma/common/lzip_decoder.c",
    # integrity checks
    "liblzma/check/check.c",
    "liblzma/check/crc32_fast.c",
    "liblzma/check/crc64_fast.c",
    "liblzma/check/sha256.c",
    # LZ, LZMA1/LZMA2 and the range coder
    "liblzma/lz/lz_encoder.c",
    "liblzma/lz/lz_encoder_mf.c",
    "liblzma/lz/lz_decoder.c",
    "liblzma/lzma/lzma_encoder_presets.c",
    "liblzma/lzma/lzma_encoder.c",
    "liblzma/lzma/lzma_encoder_optimum_fast.c",
    "liblzma/lzma/lzma_encoder_optimum_normal.c",
    "liblzma/lzma/fastpos_table.c",
    "liblzma/lzma/lzma_decoder.c",
    "liblzma/lzma/lzma2_encoder.c",
    "liblzma/lzma/lzma2_decoder.c",
    "liblzma/rangecoder/price_table.c",
    # delta
    "liblzma/delta/delta_common.c",
    "liblzma/delta/delta_encoder.c",
    "liblzma/delta/delta_decoder.c",
    # BCJ
    "liblzma/simple/simple_coder.c",
    "liblzma/simple/simple_encoder.c",
    "liblzma/simple/simple_decoder.c",
    "liblzma/simple/x86.c",
    "liblzma/simple/powerpc.c",
    "liblzma/simple/ia64.c",
    "liblzma/simple/arm.c",
    "liblzma/simple/armthumb.c",
    "liblzma/simple/arm64.c",
    "liblzma/simple/sparc.c",
    "liblzma/simple/riscv.c",
]

_FILTERS = [
    "LZMA1",
    "LZMA2",
    "DELTA",
    "X86",
    "POWERPC",
    "IA64",
    "ARM",
    "ARMTHUMB",
    "ARM64",
    "SPARC",
    "RISCV",
]

# _GNU_SOURCE is configure's AC_USE_SYSTEM_EXTENSIONS, which every xz build
# defines: a host build against glibc under -std=c11 needs it for sigset_t
# (common/mythread.h) and PATH_MAX (common/tuklib_cgroup.c, __linux__ only).
DEFINES = [
    "-D_GNU_SOURCE=1",
    "-DHAVE_STDINT_H=1",
    "-DHAVE_INTTYPES_H=1",
    "-DHAVE_STDBOOL_H=1",
    "-DHAVE__BOOL=1",
    "-DSIZEOF_SIZE_T=__SIZEOF_SIZE_T__",
    "-DHAVE_VISIBILITY=1",
    "-DNDEBUG",
    "-DTUKLIB_SYMBOL_PREFIX=lzma_",
    "-DHAVE_CHECK_CRC32=1",
    "-DHAVE_CHECK_CRC64=1",
    "-DHAVE_CHECK_SHA256=1",
    "-DHAVE_INTERNAL_SHA256=1",
    *(f"-DHAVE_ENCODER_{f}=1" for f in _FILTERS),
    *(f"-DHAVE_DECODER_{f}=1" for f in _FILTERS),
    *(f"-DHAVE_MF_{m}=1" for m in ("HC3", "HC4", "BT2", "BT3", "BT4")),
    "-DHAVE_LZIP_DECODER=1",
]

# The include directories liblzma's own sources compile with
# (src/liblzma/Makefile.am, liblzma_la_CPPFLAGS).
_INTERNAL_INCLUDE = [
    "liblzma/api",
    "liblzma/common",
    "liblzma/check",
    "liblzma/lz",
    "liblzma/rangecoder",
    "liblzma/lzma",
    "liblzma/delta",
    "liblzma/simple",
    "common",
]


def sources(root):
    """liblzma's C sources."""
    return [Path(root) / DIR / s for s in SOURCES]


def internal_include(root):
    """The include flags liblzma's sources compile with."""
    return [f"-I{Path(root) / DIR / d}" for d in _INTERNAL_INCLUDE]


def api_dir(root):
    """src/liblzma/api: lzma.h, and lzma/ with its subheaders."""
    return Path(root) / DIR / "liblzma/api"


def include(root):
    """The include flag of lzma.h for a consumer."""
    return [f"-I{api_dir(root)}"]
