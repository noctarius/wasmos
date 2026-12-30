/* termline_wcwidth.c - the wcwidth libtsm lays out cells with, for termline.c.
 *
 * libs/libtsm/external/wcwidth/wcwidth.c (MIT, a port of jquast/wcwidth) is
 * compiled here as it is, under the name termline_wcwidth, so a line editor
 * erases exactly the columns libterm drew. The rename keeps it apart from
 * libterm.wlp's own copy (hidden there) and from any libc wcwidth. */
#include <stddef.h>

#define wcwidth termline_wcwidth
#include "../../libs/libtsm/external/wcwidth/wcwidth.c"
