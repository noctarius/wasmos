/* pic_libs_pie - a position-independent main module that links the
 * position-independent nanosvg, TinyVG and Monocypher archives (lib/pic) and
 * takes the C library from libc.wlp (docs/architecture/41-dynamic-libraries.md).
 * It parses an SVG with nanosvg, encodes it as TinyVG and decodes it back, and
 * hashes "abc" with BLAKE2b-512 (RFC 7693, Appendix A: the digest starts
 * ba 80 a5 3f). */
#include <monocypher.h>
#include <nanosvg.h>
#include <stdio.h>
#include <stdlib.h>
#include <tinyvg.h>

static char g_svg[] = "<svg xmlns='http://www.w3.org/2000/svg' width='8' height='4'>"
                      "<rect width='8' height='4' fill='#ff0000'/></svg>";

static int count_shapes(const NSVGimage* image) {
    int n = 0;
    for (const NSVGshape* s = image->shapes; s; s = s->next) {
        ++n;
    }
    return n;
}

int main(void) {
    NSVGimage* parsed = nsvgParse(g_svg, "px", 96.0f);
    if (!parsed) {
        printf("pic_libs_pie: svg refused\n");
        return 1;
    }
    uint8_t* tvg = NULL;
    size_t tvg_len = 0;
    NSVGimage* decoded = NULL;
    if (tvg_encode(parsed, &tvg, &tvg_len, NULL) != TVG_OK ||
        tvg_decode(tvg, tvg_len, &decoded) != TVG_OK) {
        printf("pic_libs_pie: tinyvg refused\n");
        return 1;
    }
    uint8_t hash[64];
    const uint8_t abc[3] = {'a', 'b', 'c'};
    crypto_blake2b(hash, sizeof(hash), abc, sizeof(abc));
    printf("pic_libs_pie: %d %d %d %02x%02x%02x%02x\n",
           (int)decoded->width,
           (int)decoded->height,
           count_shapes(decoded),
           hash[0],
           hash[1],
           hash[2],
           hash[3]);
    nsvgDelete(decoded);
    nsvgDelete(parsed);
    free(tvg);
    return 0;
}
