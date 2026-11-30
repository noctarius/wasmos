/* stdio_internal.h - libc-private formatting and scanning engines.
 *
 * The format engine lives in stdio.c and the scan engine in scanf.c; the FILE
 * front ends (fprintf, fscanf) live in stream.c beside the stream table. This
 * header is how they share the engines without exporting them to applications:
 * it is not staged into the SDK sysroot. */
#ifndef WASMOS_LIBC_STDIO_INTERNAL_H
#define WASMOS_LIBC_STDIO_INTERNAL_H

#include <stdarg.h>

/* Character-at-a-time output; ctx is typed per sink. */
typedef void (*stdio_emit_fn)(void* ctx, char ch);

/* Format `format` through `emit`, with the conversions documented on
 * vsnprintf in stdio.h. Returns 0, or -1 on a NULL emit/format or a format
 * string ending in a bare '%'. */
int libc_vformat(stdio_emit_fn emit, void* ctx, const char* format, va_list args);

/* Input source of the scan engine. `get` returns the next byte (0..255) or -1
 * at the end of input; `unget` pushes back the byte most recently returned, and
 * is called at most once between two `get` calls. */
typedef struct {
    int (*get)(void* ctx);
    void (*unget)(void* ctx, int ch);
    void* ctx;
} libc_scan_source_t;

/* Scan `format` from `src`, with the conversions documented on vsscanf in
 * stdio.h. Returns the number of assignments made, or EOF when the input ended
 * before the first conversion. */
int libc_vscan(const libc_scan_source_t* src, const char* format, va_list args);

/* Called by exit() before the process ends, when set: the first fopen sets it
 * to the function that writes out every stream's buffered bytes. A hook rather
 * than a call so that a program that never opens a stream does not link the
 * stream code. Defined in process.c. */
extern void (*libc_exit_flush_hook)(void);

#endif
