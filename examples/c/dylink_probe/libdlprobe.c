/* libdlprobe.wlp - a library for dylink_probe
 * (docs/architecture/41-dynamic-libraries.md): data of its own, a constructor
 * that calls into the main module before any of its functions are called, and
 * an exported counter the main module reads. */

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
