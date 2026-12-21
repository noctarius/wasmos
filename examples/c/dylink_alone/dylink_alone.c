/* dylink_alone - a fixed-layout main module whose manifest names no library
 * (docs/architecture/41-dynamic-libraries.md): its dylink.0 NEEDED list is
 * empty, so it is a link set of one module, loaded as every link set is. It
 * calls through its own table, which is the link set's, and grows the link
 * set's one memory. */
#include <stdio.h>

static int add3(int value) {
    return value + 3;
}

/* Through a pointer, so the call is a call_indirect into the table. */
static int (*volatile g_fn)(int) = add3;

/* Prints "dylink_alone: 7 4 5": add3(4) through the table, then the memory's
 * size before and after growing it by one page (4 pages, linker.metadata). */
int main(void) {
    int called = g_fn(4);
    int before = (int)__builtin_wasm_memory_size(0);
    __builtin_wasm_memory_grow(0, 1);
    int after = (int)__builtin_wasm_memory_size(0);
    printf("dylink_alone: %d %d %d\n", called, before, after);
    return 0;
}
