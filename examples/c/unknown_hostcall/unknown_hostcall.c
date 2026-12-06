/* unknown_hostcall - the fixture behind tests/test_unknown_hostcall.py.
 *
 * Imports a host call no kernel provides (wasmos.no_such_hostcall). The kernel
 * refuses the package at spawn, before a process exists, so neither line below
 * is ever printed; a kernel that started it would print the first. */
#include <stdint.h>

#include "stdio.h"
#include "wasmos/imports.h"

WASMOS_WASM_IMPORT("wasmos", "no_such_hostcall") int32_t wasmos_no_such_hostcall(int32_t value);

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;
    printf("[test] unknown-hostcall started\n");
    return wasmos_no_such_hostcall(1);
}
