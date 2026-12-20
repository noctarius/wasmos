/* dylink_probe - a fixed-layout main module that loads libdlprobe.wlp
 * (docs/architecture/41-dynamic-libraries.md): calls into the library, whose
 * constructor and functions call back into this module, and prints the
 * results. A non-position-independent module reaches the library's data only
 * through its functions. */
#include <stdio.h>

/* Defined by libdlprobe.wlp. */
extern int dlprobe_compute(int delta);

/* Called by libdlprobe.wlp. */
__attribute__((visibility("default"))) int dylink_probe_scale(int value) {
    return value * 2;
}

/* Prints "dylink_probe: 162 162": (20 * 2 + 1) * 2, twice. */
int main(void) {
    int first = dlprobe_compute(1);
    int second = dlprobe_compute(1);
    printf("dylink_probe: %d %d\n", first, second);
    return 0;
}
