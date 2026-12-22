/* libdla.wlp - the library dlopen_probe loads by path
 * (docs/architecture/41-dynamic-libraries.md, "dlopen"). It needs libdlb.wlp,
 * which is found next to it; its constructor calls into the main module and
 * reads libdlb's data, so it reads 21 only when libdlb's constructor ran
 * first; its data holds pointers, valid only once its relocations ran; it
 * exports a counter and calls through a function pointer the main module
 * hands it. */

/* Defined by the main module (dlopen_probe.c). */
extern int dlopen_probe_scale(int x);
/* Defined by libdlb.wlp. */
extern int dlb_twice(int x);
extern int dlb_ready;

static const char* const k_names[] = {"zero", "one", "two"};

/* Set by the constructor: 0 until it has run. */
static int g_base;

/* Calls of dla_compute so far. */
int dla_calls;

__attribute__((constructor)) static void dla_init(void) {
    g_base = dlopen_probe_scale(10) + dlb_ready;
}

/* 2 * (g_base + x), through libdlb. */
int dla_compute(int x) {
    dla_calls++;
    return dlb_twice(g_base + x);
}

/* f(x): a call through the link set's table into the main module. */
int dla_apply(int (*f)(int), int x) {
    return f(x);
}

const char* dla_name(int i) {
    return k_names[i];
}
