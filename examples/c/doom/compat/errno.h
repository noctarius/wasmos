/* errno.h - doomgeneric's only use of errno, for the doom example alone.
 *
 * WASMOS has no errno channel (docs/toolchain.md, "Runtime libraries"): failure
 * is the packed code a call returns. The engine compiles one comparison against
 * errno (m_misc.c, M_FileExists: was a failed fopen a directory?), so this
 * header gives it an errno that is always 0. The comparison is then false, and
 * a failed open reads as "does not exist", which is the answer a missing WAD
 * or config file needs. It is on the doom example's include path only, never
 * in the SDK sysroot. */
#ifndef WASMOS_DOOM_COMPAT_ERRNO_H
#define WASMOS_DOOM_COMPAT_ERRNO_H

#define errno 0
#define EISDIR 21

#endif
