/* dylink_probe - a fixed-layout main module that loads libdlprobe.wlp
 * (docs/architecture/41-dynamic-libraries.md): calls into the library, whose
 * constructor and functions call back into this module, and prints the
 * results. A non-position-independent module reaches the library's data only
 * through its functions. */
#include <stdio.h>

/* Defined by libdlprobe.wlp. */
extern int dlprobe_compute(int delta);
extern int dlprobe_apply(int (*f)(int), int x);
extern int dlprobe_via_got(int x);
extern int (*dlprobe_local(void))(int);

/* Called by libdlprobe.wlp. */
__attribute__((visibility("default"))) int dylink_probe_scale(int value) {
    return value * 2;
}

static int add3(int value) {
    return value + 3;
}

/* Prints "dylink_probe: 82 82": (20 * 2 + 1) * 2, twice; then
 * "dylink_probe: pointers 7 10 52 54": the library calling this module's
 * add3(4) and dylink_probe_scale(5) through pointers, its own function
 * (6 + 6 + 40) through a pointer this module hands back to it, and this module
 * calling that function (7 + 7 + 40) through the pointer itself. */
int main(void) {
    int first = dlprobe_compute(1);
    int second = dlprobe_compute(1);
    printf("dylink_probe: %d %d\n", first, second);
    int local = dlprobe_apply(add3, 4);
    int got = dlprobe_via_got(5);
    int (*lib_fn)(int) = dlprobe_local();
    int lib = dlprobe_apply(lib_fn, 6);
    int direct = lib_fn(7);
    printf("dylink_probe: pointers %d %d %d %d\n", local, got, lib, direct);
    return 0;
}
