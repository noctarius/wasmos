/* args.h - argument lists and the command-line text people write.
 *
 * A process's arguments travel as a LIST: each argument followed by a NUL,
 * the length counting every byte (wasmos_spawn_info.h). Nothing between the
 * spawner and the child splits or joins text, so an argument may hold spaces.
 * Text a person writes -- a shell line, a script's `exec`, sysinit.rc, a
 * supervisor spec's `-- args` -- becomes a list here, once, at that edge.
 *
 * The text form: arguments are separated by runs of spaces and tabs.
 *   '...'   everything up to the next ' is literal
 *   "..."   literal except \" and \\, which give " and \
 *   \c      outside quotes, the character c itself
 * Quoted and unquoted parts next to each other form one argument (a"b c"
 * gives `ab c`), and "" or '' is an empty argument. */
#ifndef WASMOS_LIBC_WASMOS_ARGS_H
#define WASMOS_LIBC_WASMOS_ARGS_H

#include <stdint.h>

#include "../../../../abi/generated/c/wasmos_status.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Split `text` (NUL-terminated) into an argument list in out[0..cap).
 * Returns the list's length in bytes (0 for no arguments), or
 * WASMOS_ERR_ARGS_UNTERMINATED_QUOTE, or WASMOS_ERR_ARGS_TOO_LONG when the
 * list does not fit `cap`. `out` is undefined after an error. */
int32_t wasmos_args_from_text(const char* text, char* out, uint32_t cap);

/* Append `arg` to the text in out[0..len), as text wasmos_args_from_text reads
 * back as that one argument: unchanged when it needs no quoting, otherwise in
 * "..." with " and \ escaped; a space goes before it when len > 0. The text
 * stays NUL-terminated. Returns the new length, or WASMOS_ERR_ARGS_TOO_LONG
 * (out unchanged past len) when it does not fit `cap`, its NUL included. */
int32_t wasmos_args_quote_append(char* out, uint32_t cap, uint32_t len, const char* arg);

/* The argument list list[0..list_len) as text, each argument quoted only as
 * far as it needs to be: wasmos_args_from_text gives the list back. Returns
 * the text's length, or WASMOS_ERR_ARGS_TOO_LONG. */
int32_t wasmos_args_to_text(const char* list, uint32_t list_len, char* out, uint32_t cap);

#ifdef __cplusplus
}
#endif

#endif
