"""zstd (libs/zstd, a subtree vendored unmodified) as libzstd.wlp builds it:
the compressor and decompressor of lib/ with no legacy format decoders, no
multithreading, no assembly and no dictionary builder, compiled from an
explicit source list instead of running upstream's Makefile or CMake.

- No assembly: ZSTD_DISABLE_ASM leaves out the x86_64 Huffman decoder
  (decompress/huf_decompress_amd64.S); the C decoder runs everywhere. There
  are no SIMD paths on wasm32 (zstd's are SSE2/NEON/BMI2, all
  compiler-gated).
- No threads: ZSTD_MULTITHREAD stays undefined, so neither
  compress/zstdmt_compress.c nor common/pool.c and common/threading.c (which
  only the multithreaded compressor and the dictionary builder use) is built.
- No legacy formats: ZSTD_LEGACY_SUPPORT=0, so no lib/legacy decoder.
- No tracing hooks: ZSTD_NO_TRACE, so no weak ZSTD_trace_* symbols.
- XXH_NAMESPACE=ZSTD_ prefixes the bundled xxHash as upstream's Makefile
  does, so a program that links its own xxHash beside the library does not
  collide with it.
- No lib/dictBuilder: dictionary training is out of scope (#825).

zstd's public headers are lib/ itself; the SDK stages zstd.h and
zstd_errors.h, not zdict.h (no dictionary builder)."""

from pathlib import Path

DIR = "libs/zstd/lib"

SOURCES = [
    "common/debug.c",
    "common/entropy_common.c",
    "common/error_private.c",
    "common/fse_decompress.c",
    "common/xxhash.c",
    "common/zstd_common.c",
    "compress/fse_compress.c",
    "compress/hist.c",
    "compress/huf_compress.c",
    "compress/zstd_compress.c",
    "compress/zstd_compress_literals.c",
    "compress/zstd_compress_sequences.c",
    "compress/zstd_compress_superblock.c",
    "compress/zstd_double_fast.c",
    "compress/zstd_fast.c",
    "compress/zstd_lazy.c",
    "compress/zstd_ldm.c",
    "compress/zstd_opt.c",
    "compress/zstd_preSplit.c",
    "decompress/huf_decompress.c",
    "decompress/zstd_ddict.c",
    "decompress/zstd_decompress.c",
    "decompress/zstd_decompress_block.c",
]

DEFINES = [
    "-DZSTD_DISABLE_ASM",
    "-DZSTD_LEGACY_SUPPORT=0",
    "-DZSTD_NO_TRACE",
    "-DXXH_NAMESPACE=ZSTD_",
]


def sources(root):
    """zstd's C sources."""
    return [Path(root) / DIR / s for s in SOURCES]


def public_headers(root):
    """The zstd headers the SDK stages: the API libzstd.wlp exports."""
    return [Path(root) / DIR / h for h in ("zstd.h", "zstd_errors.h")]


def include(root):
    """The include flag of zstd's public headers."""
    return [f"-I{Path(root) / DIR}"]
