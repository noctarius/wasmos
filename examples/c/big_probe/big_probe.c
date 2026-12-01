/* big_probe - the fixture behind tests/test_spawn_large_module.py.
 *
 * The module itself is tiny; examples/c/BUILD.py pads its wasm with a custom
 * section of several MiB (scripts/wasm_custom_pad.py) so the signed package is
 * larger than one transfer buffer. Both runtimes skip custom sections, so the
 * padding only has to arrive: the package signature covers every byte, and a
 * package that reaches the kernel short or altered is refused before this runs.
 * Printing the marker therefore means the whole package was loaded. */
#include "stdio.h"

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;
    printf("[test] big-probe ok\n");
    return 0;
}
