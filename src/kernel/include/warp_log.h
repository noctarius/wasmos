/* warp_log.h - the per-thread line WARP's log statements are assembled in
 * (warp/log_line.c, warp/kernel_logger.cpp).
 *
 * WARP reports a diagnostic as a chain of pieces (vb::ILogger << ...) ended by
 * a '\n' or vb::endStatement. The pieces of one statement are collected in the
 * line of the thread that logs them and reach the kernel log in one klog_write,
 * so another writer's output cannot land inside the statement
 * (docs/architecture/17-console-io-and-character-device.md). A statement is
 * built synchronously by one thread, which may be preempted or migrate between
 * its pieces, so the line belongs to the thread, like its exception checkpoint
 * (warp_exception.h). */
#ifndef WASMOS_WARP_LOG_H
#define WASMOS_WARP_LOG_H

#include <stddef.h>
#include <stdint.h>

/* Bytes of one line, its terminator included: the line klog_printf formats
 * (klog.h).  A kernel-log write stays whole at any length -- serial_write holds
 * the serial lock across it and publishes its console records in order -- so a
 * statement of up to WARP_LOG_LINE_MAX - 1 bytes is never split. */
#define WARP_LOG_LINE_MAX 512u

/* The tag every WARP line starts with. */
#define WARP_LOG_TAG "[warp] "

typedef struct warp_log_line {
    char text[WARP_LOG_LINE_MAX];
    /* Bytes of text collected so far, below WARP_LOG_LINE_MAX. */
    uint16_t len;
    /* 1 when the statement being collected outgrew one line and its first part
     * was written: the rest continues it, without a second tag. */
    uint8_t continued;
} warp_log_line_t;

#ifdef __cplusplus
extern "C" {
#endif

/* The calling thread's line, which stays with the thread when it is switched out
 * or moves to another CPU: the pointer is valid for the thread's lifetime.
 * Before the scheduler runs a thread on this CPU, the CPU's own line (one per CPU,
 * as warp_exception_get_checkpoint). */
warp_log_line_t* warp_log_line_current(void);

/* Append `n` bytes of WARP's own text at `s` to `line`. A line's first byte is
 * preceded by WARP_LOG_TAG, except in the continuation of an overlong
 * statement. A '\n' ends the statement: the line is written with one klog_write
 * and emptied. A line that reaches WARP_LOG_LINE_MAX - 1 bytes without one is
 * written as it stands and the statement continues in the next. NULL `s`
 * appends nothing. */
void warp_log_line_append(warp_log_line_t* line, const char* s, size_t n);

/* As warp_log_line_append, for text taken from a module (an import's module or
 * field name, a signature), which may hold any byte: a control byte (below
 * 0x20, or 0x7F), NUL and '\n' included, is appended as '?', so the text can
 * neither cut the written line short nor end the statement. */
void warp_log_line_append_data(warp_log_line_t* line, const char* s, size_t n);

/* Append `value` in decimal, as warp_log_line_append. */
void warp_log_line_append_u32(warp_log_line_t* line, uint32_t value);

/* End the statement being collected: append the '\n' that writes it. */
void warp_log_line_end(warp_log_line_t* line);

/* Write what a statement cut short left in `line`, ended with a '\n', so it
 * neither is lost nor opens the thread's next statement; an empty line stays
 * as it is.  __cxa_throw (warp/cxx_abi.cpp) calls it for the throwing thread,
 * whose longjmp skips the rest of whatever statement it was collecting, before
 * it reports the throw. */
void warp_log_line_abandon(warp_log_line_t* line);

#ifdef __cplusplus
}
#endif

#endif
