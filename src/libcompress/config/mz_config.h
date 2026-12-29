#ifndef MZ_CONFIG_H
#define MZ_CONFIG_H

/* mz_config.h - minizip-ng's configuration header, which its CMake build
 * generates from mz_config.h.cmakein (libs/minizip-ng) and which
 * scripts/buildgen/minizip_sources.py's build replaces with this one. The
 * values describe WASMOS libc, and hold on every host the unit suites build
 * on: mz_zip.c reads only the integer-header switches, and the directory,
 * file-offset and symlink switches belong to mz_os_posix.c and
 * mz_strm_os_posix.c, which libcompress does not compile. */

#define HAVE_DIRENT_H 0
#define HAVE_SYS_DIRENT_H 0
#define HAVE_INTTYPES_H 1
#define HAVE_STDINT_H 1
#define HAVE_PDIR 0
#define HAVE_FSEEKO 0
#define HAVE_SYMLINK 0
#define HAVE_READLINK 0

#endif
