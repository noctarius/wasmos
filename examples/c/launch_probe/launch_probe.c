/* launch_probe - the fixture an Applications menu entry starts
 * (tests/test_workbench_apps.py).
 *
 * Its manifest's [app] table gives it one launcher, in the "Tests" category,
 * with fixed arguments, so the workbench lists it and starting it from the
 * catalog passes those arguments. It prints each one bracketed, so where one
 * ends shows, and exits:
 *   [test] launch_probe argv=[<first>][<second>]...
 * No preconditions. */
#include <stdio.h>

int main(int argc, char** argv) {
    printf("[test] launch_probe argv=");
    for (int i = 1; i < argc; ++i)
        printf("[%s]", argv[i]);
    printf("\n");
    return 0;
}
