/* nanosvg_impl.c - the one translation unit that compiles nanosvg's parser and
 * rasterizer (libs/nanosvg, header-only, vendored unmodified). The packer, the
 * SDK's libnanosvg.a and the host tests build this file; everything else
 * includes nanosvg.h / nanosvgrast.h for the declarations only. */
#define NANOSVG_IMPLEMENTATION
#define NANOSVGRAST_IMPLEMENTATION
#include "nanosvg.h"
#include "nanosvgrast.h"
