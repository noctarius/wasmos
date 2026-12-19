/* cli_path.h - the shell's lexical path join for its logical working
 * directory. */
#ifndef WASMOS_CLI_PATH_H
#define WASMOS_CLI_PATH_H

#include <stddef.h>

/* Join `path` onto the absolute directory `cwd` into `out` (`cap` bytes, NUL
 * included), by text alone: an absolute `path` replaces `cwd`, `.` and empty
 * components drop out, and `..` removes the previous component and stops at
 * the root. No component is looked up, so a symbolic link in `cwd` stays as
 * written and `..` after it returns to the link's directory -- the logical
 * path a shell shows (docs/architecture/18-filesystem-stack.md, "Symbolic
 * Links").
 *
 * Returns 0, or -1 when an argument is NULL, `cwd` is not absolute, or the
 * path, at any point of the join, does not fit `out`; `out` is then empty when
 * `cap` allows. */
int cli_path_join(const char* cwd, const char* path, char* out, size_t cap);

#endif
