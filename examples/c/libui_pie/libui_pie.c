/* libui_pie - a position-independent main module that takes the widget
 * toolkit from libui.wlp (docs/architecture/41-dynamic-libraries.md): its link
 * set is the main module, libui.wlp, libsys.wlp and libc.wlp. It calls libui
 * without opening a window. */
#include <stdio.h>
#include <wasmos/libui.h>

int main(void) {
    ui_rect_t r = {10, 10, 20, 20};
    int inside = ui_point_in_bounds(15, 15, r);
    int outside = ui_point_in_bounds(30, 15, r);
    printf("libui_pie: %d %d\n", inside, outside);
    return 0;
}
