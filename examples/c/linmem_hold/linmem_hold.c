/* linmem_hold - test fixture: grow linear memory, then hold it.
 *
 * Usage: linmem_hold
 *
 * Grows linear memory by 1 MiB, which under WARP moves it into the process's
 * dedicated linear-memory VA slot, writes one byte into every page of it so
 * the whole MiB is committed (WARP commits grown pages on first access), and
 * then blocks on its own endpoint so the slot stays taken.
 * tests/test_linmem_slots.py spawns these until the slots run out, to show
 * that a module whose linear memory cannot get a slot is refused rather than
 * run from a block that relocates when it grows; tests/test_cli.py reads the
 * committed MiB back from `ps`.
 *
 * Prints "linmem-hold: holding" once the grow succeeded, or "linmem-hold: grow
 * failed" and exits 1. */
#include <stdint.h>

#include "stdio.h"
#include "wasmos/ipc.h"

int main(void) {
    int32_t first_page = __builtin_wasm_memory_grow(0, 16);
    if (first_page < 0) {
        puts("linmem-hold: grow failed");
        return 1;
    }
    volatile uint8_t* grown = (volatile uint8_t*)((uintptr_t)first_page * 65536u);
    for (uint32_t off = 0; off < 16u * 65536u; off += 4096u) {
        grown[off] = 1;
    }
    int32_t endpoint = wasmos_ipc_create_endpoint();
    puts("linmem-hold: holding");
    /* Nothing ever sends here: the receive parks the process for good. */
    wasmos_ipc_message_t ignored;
    while (endpoint >= 0) {
        (void)wasmos_ipc_recv_message(endpoint, &ignored);
    }
    return 0;
}
