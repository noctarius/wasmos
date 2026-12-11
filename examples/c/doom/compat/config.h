/* config.h - the build configuration chocolate-doom's sources expect, for the
 * doom example alone.
 *
 * chocolate-doom generates config.h at configure time; its OPL music sources
 * (libs/chocolate-doom/src/i_oplmusic.c, midifile.c) include it through their
 * doomtype.h. doomgeneric's engine has a config.h of its own beside its
 * sources, which a quoted include finds first, so this one reaches only
 * chocolate-doom's files. WASMOS's libc declares strcasecmp and strncasecmp
 * (strings.h), so doomtype.h must not map them to the Windows names. */
#ifndef WASMOS_DOOM_COMPAT_CONFIG_H
#define WASMOS_DOOM_COMPAT_CONFIG_H

#define HAVE_DECL_STRCASECMP 1
#define HAVE_DECL_STRNCASECMP 1
#define PACKAGE_STRING "Doom (WASMOS)"

#endif
