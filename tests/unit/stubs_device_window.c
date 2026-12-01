/* device_window_release for the host suites that link capability.c, which owns
 * the window references of a spawn profile. It records each release so a suite
 * can check which references a record dropped; there are no mappings here. */
#include "device_window.h"

#include "stubs_device_window.h"

uint64_t g_stub_window_released[STUB_WINDOW_RELEASE_LOG];
uint32_t g_stub_window_release_count;

void device_window_release(uint64_t kva) {
    if (g_stub_window_release_count < STUB_WINDOW_RELEASE_LOG) {
        g_stub_window_released[g_stub_window_release_count] = kva;
    }
    g_stub_window_release_count++;
}
