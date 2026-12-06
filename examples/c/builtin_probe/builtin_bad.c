/* builtin_bad - a fixture behind tests/test_unknown_hostcall.py.
 *
 * Imports a "builtin" function neither runtime provides. Every kernel refuses
 * the package at spawn, so the line below is never printed. */
#include <stdint.h>

#include "stdio.h"
#include "wasmos/imports.h"

WASMOS_WASM_IMPORT("builtin", "no_such_builtin") int32_t builtin_no_such(int32_t value);

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;
    printf("[test] builtin-bad started\n");
    return builtin_no_such(1);
}
