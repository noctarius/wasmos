/* libdlb.wlp - the library libdla.wlp needs, loaded by dlopen before it (doc
 * 41, "dlopen"): a constructor libdla's constructor depends on, data and a
 * function libdla imports. */

/* 1 once the constructor has run. */
int dlb_ready;

__attribute__((constructor)) static void dlb_init(void) {
    dlb_ready = 1;
}

int dlb_twice(int x) {
    return 2 * x;
}
