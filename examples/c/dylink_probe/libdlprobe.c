/* libdlprobe.wlp - a library for dylink_probe
 * (docs/architecture/41-dynamic-libraries.md): data of its own, a constructor
 * that calls into the main module before any of its functions are called, an
 * exported counter the main module reads, and calls through function pointers
 * into the main module and into itself (the link set's shared table). */

/* Defined by the main module (dylink_probe.c). */
extern int dylink_probe_scale(int value);

/* Set by the constructor, from the main module: 0 until it has run. */
static int g_base;

/* Calls of dlprobe_compute so far. */
int dlprobe_calls;

__attribute__((constructor)) static void dlprobe_init(void) {
    g_base = dylink_probe_scale(20);
}

/* g_base + delta, scaled by the main module. */
int dlprobe_compute(int delta) {
    dlprobe_calls++;
    return dylink_probe_scale(g_base + delta);
}

/* f(x): a call through the link set's table into whichever module defines f. */
int dlprobe_apply(int (*f)(int), int x) {
    return f(x);
}

/* dylink_probe_scale(x) through a pointer: its address is a GOT.func entry,
 * a table slot the loader fills with the main module's function. */
int dlprobe_via_got(int x) {
    int (*volatile f)(int) = dylink_probe_scale;
    return f(x);
}

static int dlprobe_twice_plus_base(int v) {
    return v + v + g_base;
}

/* memory.grow and memory.size from this library's instance: the link set's
 * one size, grown up to the link set's maximum (the main module's). */
int dlprobe_grow(int pages) {
    return __builtin_wasm_memory_grow(0, pages);
}
int dlprobe_mem_size(void) {
    return __builtin_wasm_memory_size(0);
}

/* A pointer to a function of this library: its own table element. */
int (*dlprobe_local(void))(int) {
    return dlprobe_twice_plus_base;
}
