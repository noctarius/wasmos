/* fs_sim_libc.c - the C library calls the simulated kernel and stub
 * fs-manager (chan_sim.c, fs_chan_host.c) make that a Go module's C shims do
 * not link: TinyGo's runtime brings memcpy, memmove and memset, and
 * go_c_heap.c the allocator. Built only into the Go fs-layer test
 * (test_fs_layer.go, go_sim_target.py). */
#include <stddef.h>

size_t strlen(const char* s) {
    size_t n = 0;
    while (s[n] != '\0') {
        ++n;
    }
    return n;
}

int memcmp(const void* a, const void* b, size_t n) {
    const unsigned char* x = a;
    const unsigned char* y = b;
    for (size_t i = 0; i < n; ++i) {
        if (x[i] != y[i]) {
            return x[i] < y[i] ? -1 : 1;
        }
    }
    return 0;
}
