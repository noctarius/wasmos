"""zlib-ng (libs/zlib-ng, a subtree vendored unmodified) as libz.wlp builds it:
the zlib-compat API with architecture optimizations off, the build that
upstream's CMake makes with ZLIB_COMPAT=ON WITH_OPTIM=OFF
WITH_RUNTIME_CPU_DETECTION=OFF WITH_GZFILEOP=OFF, compiled from an explicit
source list instead of running CMake.

- No arch/<cpu> directory: only the portable C of arch/generic, every
  fallback included (WITH_ALL_FALLBACKS), called directly
  (DISABLE_RUNTIME_CPU_DETECTION), so neither functable.c's dispatch nor
  cpu_features.c is built. No SIMD, no assembly, no threads.
- The CRC-32 is upstream's default Chorba variant, plain C
  (arch/generic/crc32_chorba_c.c).
- Internal symbols are hidden (HAVE_VISIBILITY_HIDDEN), so a shared build
  exports zlib's API and nothing else.
- TODO(#1167): no gzFile layer (gzlib.c, gzread.c, gzwrite.c): it reports
  failures through errno, which libc does not have, so zlib.h's gz* functions
  stay undefined.

CMake generates three public headers from templates; headers() writes them
the same way into the build directory."""

from pathlib import Path

DIR = "libs/zlib-ng"

SOURCES = [
    "adler32.c",
    "compress.c",
    "crc32.c",
    "crc32_braid_comb.c",
    "deflate.c",
    "deflate_fast.c",
    "deflate_huff.c",
    "deflate_medium.c",
    "deflate_quick.c",
    "deflate_rle.c",
    "deflate_slow.c",
    "deflate_stored.c",
    "infback.c",
    "inflate.c",
    "inftrees.c",
    "insert_string.c",
    "insert_string_roll.c",
    "trees.c",
    "uncompr.c",
    "zutil.c",
    "arch/generic/adler32_c.c",
    "arch/generic/adler32_fold_c.c",
    "arch/generic/chunkset_c.c",
    "arch/generic/compare256_c.c",
    "arch/generic/crc32_braid_c.c",
    "arch/generic/crc32_chorba_c.c",
    "arch/generic/crc32_fold_c.c",
    "arch/generic/slide_hash_c.c",
]

# The definitions CMake adds for the configuration above (CMakeLists.txt),
# with the compiler checks answered for clang.
DEFINES = [
    "-DZLIB_COMPAT",
    "-DWITH_ALL_FALLBACKS",
    "-DDISABLE_RUNTIME_CPU_DETECTION",
    "-DHAVE_BUILTIN_CTZ",
    "-DHAVE_BUILTIN_CTZLL",
    "-DHAVE_BUILTIN_ASSUME_ALIGNED",
    "-DHAVE_ATTRIBUTE_ALIGNED",
    "-DHAVE_VISIBILITY_HIDDEN",
]

# Where headers() writes the generated public headers, in the build directory.
GEN_DIR = "gen/zlib-ng"


def sources(root):
    """zlib-ng's C sources."""
    return [Path(root) / DIR / s for s in SOURCES]


def headers(b):
    """Write zlib.h, zconf.h and zlib_name_mangling.h as CMake's
    configure_file would for an empty ZLIB_SYMBOL_PREFIX and no unistd.h, and
    return the include flags of the generated and the source directory, in
    that order. zconf.h.in's only configure line is `#ifdef HAVE_UNISTD_H`,
    which is the `#if 0` CMake writes as long as nothing defines
    HAVE_UNISTD_H."""
    src = b.root / DIR
    templates = {
        "zlib.h": "zlib.h.in",
        "zconf.h": "zconf.h.in",
        "zlib_name_mangling.h": "zlib_name_mangling.h.empty",
    }
    for out, template in templates.items():
        path = src / template
        b.regen_on(path)
        b.write_file(
            f"{GEN_DIR}/{out}", path.read_text().replace("@ZLIB_SYMBOL_PREFIX@", "")
        )
    return [f"-I{b.out / GEN_DIR}", f"-I{src}"]
