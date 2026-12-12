/* launch_probe - the fixture an Applications menu entry starts
 * (tests/test_workbench_apps.py).
 *
 * Its manifest's [app] table gives it one launcher, in the "Tests" category,
 * with fixed arguments, so the workbench lists it and starting it from the
 * catalog passes those arguments. It prints them and exits:
 *   [test] launch_probe args=<the argument text>
 * No preconditions. */
#include <stdio.h>

#include "wasmos/startup.h"

int main(void) {
    char args[128];
    args[0] = '\0';
    (void)wasmos_startup_args(args, sizeof(args));
    printf("[test] launch_probe args=%s\n", args);
    return 0;
}
