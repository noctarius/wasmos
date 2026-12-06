/* builtin_ok - a fixture behind tests/test_unknown_hostcall.py.
 *
 * Imports one of the functions WARP links itself, builtin.isFunctionLinked
 * ((i32) -> i32: whether the imported function at that index is linked). WARP
 * provides it, so a WARP kernel admits and runs the package; wasm3 links no
 * "builtin" module and refuses it at spawn. */
#include <stdint.h>

#include "stdio.h"
#include "wasmos/imports.h"

WASMOS_WASM_IMPORT("builtin", "isFunctionLinked") int32_t builtin_is_function_linked(int32_t index);

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;
    printf("[test] builtin-ok linked=%d\n", (int)builtin_is_function_linked(0));
    return 0;
}
