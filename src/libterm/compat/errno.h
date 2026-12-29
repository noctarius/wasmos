/* errno.h - the errno libtsm compiles against, on libterm.wlp's include path
 * only, never in the SDK sysroot.
 *
 * WASMOS has no errno channel (docs/toolchain.md, "Runtime libraries"): a
 * failure is the code a call returns. libtsm returns -E* codes from its own
 * functions, and its logging helper (shl-llog.h, llog_format) saves and
 * restores errno around the log callback, so it needs the four codes it
 * names and an errno that is an lvalue. That errno is a variable of
 * libterm.wlp's own (libterm.c), which nothing else reads; the codes never
 * leave the library, which answers with packed codes (wasmos/libterm.h). */
#ifndef WASMOS_LIBTERM_COMPAT_ERRNO_H
#define WASMOS_LIBTERM_COMPAT_ERRNO_H

extern int wasmos_term_errno;
#define errno wasmos_term_errno

#define ENOENT 2
#define EAGAIN 11
#define ENOMEM 12
#define EINVAL 22

#endif
