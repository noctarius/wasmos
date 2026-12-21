/* libc_pie - a position-independent main module that takes the C library
 * from libc.wlp (docs/architecture/41-dynamic-libraries.md). It reaches
 * libc's data (stdout), hands libc a callback into itself (qsort), and makes
 * libc's allocator grow the link set's memory. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int ascending(const void* a, const void* b) {
    return *(const int*)a - *(const int*)b;
}

int main(void) {
    int v[4] = {3, 1, 4, 2};
    qsort(v, 4, sizeof(v[0]), ascending);
    fprintf(stdout, "libc_pie: %d %d %d %d\n", v[0], v[1], v[2], v[3]);

    /* Larger than the initial memory: libc.wlp's allocator grows it. */
    size_t big = 512u * 1024u;
    unsigned char* p = malloc(big);
    if (p == NULL) {
        printf("libc_pie: malloc failed\n");
        return 1;
    }
    memset(p, 0x5a, big);
    unsigned sum = (unsigned)p[0] + (unsigned)p[big - 1u];
    free(p);
    printf("libc_pie: grown %u\n", sum);
    return 0;
}
