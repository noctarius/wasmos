/* libtls_facade.h - what the facade files of libtls.wlp share; hidden from
 * the library's exports (src/libtls/BUILD.py links the facade with default
 * visibility, so these carry their own). */
#ifndef WASMOS_LIBTLS_FACADE_H
#define WASMOS_LIBTLS_FACADE_H

#include <stdint.h>

/* The status of a bridged call (WASMOS_NLIB_DONE or a packed code), or the
 * native function's value when the call completed. */
__attribute__((visibility("hidden"))) int32_t libtls_answer(int32_t status, int32_t value);

/* Starts the native crypto core once per process, before its first use:
 * 0, or the code its start failed with (the next call tries again). */
__attribute__((visibility("hidden"))) int32_t libtls_ready(void);

#endif
