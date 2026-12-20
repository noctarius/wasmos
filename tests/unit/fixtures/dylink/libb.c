int b_value = 40;
static int b_bss[32];
static int b_ctor_ran;
__attribute__((constructor)) static void b_ctor(void) {
    b_ctor_ran = 1;
}
int b_get(int i) {
    b_bss[i & 31] += i;
    return b_value + b_ctor_ran + b_bss[i & 31];
}
/* Grows the link set's one memory by `pages`, as the allocator's module does
 * (docs/architecture/41-dynamic-libraries.md, rule 5); returns the old size. */
int b_grow(int pages) {
    return __builtin_wasm_memory_grow(0, pages);
}
