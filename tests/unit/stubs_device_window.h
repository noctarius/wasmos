/* Release log of stubs_device_window.c. */
#ifndef WASMOS_STUBS_DEVICE_WINDOW_H
#define WASMOS_STUBS_DEVICE_WINDOW_H

#include <stdint.h>

#define STUB_WINDOW_RELEASE_LOG 16u

/* The kva of each release, in order; the count goes on past the log. */
extern uint64_t g_stub_window_released[STUB_WINDOW_RELEASE_LOG];
extern uint32_t g_stub_window_release_count;

#endif
