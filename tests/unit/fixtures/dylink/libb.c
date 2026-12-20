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
extern void sink(int*);
/* A function only libb's own table slot names: liba calls it through a
 * pointer (a_apply), a call_indirect into libb's instance. It runs on libb's
 * shadow stack and calls main's sink through libb's own import, so it needs
 * libb's instance state. sink increments v[0], so b_div(0) executes
 * `unreachable` inside that instance: a trap WARP raises itself on every
 * host, where a division by zero on x86_64 is a hardware fault the host
 * delivers. */
static int b_div(int x) {
    int v[4] = {x, 0, 0, 0};
    sink(v);
    if (v[0] == 1) {
        __builtin_trap();
    }
    return 100 / (v[0] - 1);
}
int (*b_get_div(void))(int) {
    return b_div;
}
