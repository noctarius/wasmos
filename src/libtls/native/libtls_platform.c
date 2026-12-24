/* libtls_platform.c - what mbedTLS calls of a C library, for libtls.wlp's
 * freestanding native payload, which links none (libtls_mbedtls_config.h).
 * The memory functions are the bridge runtime's (nbridge_mem.c); calloc and
 * free are its allocator, bound by the configuration's *_MACRO forms. */
#include <stddef.h>

/* MBEDTLS_PLATFORM_SNPRINTF_MACRO: reached only from the string renderers of
 * X.509 names and error descriptions, whose text the library never returns,
 * so it writes the empty string. */
int libtls_snprintf(char* buf, size_t size, const char* fmt, ...) {
    (void)fmt;
    if (buf != NULL && size > 0u) {
        buf[0] = '\0';
    }
    return 0;
}

size_t strlen(const char* s) {
    size_t n = 0;
    while (s[n] != '\0') {
        ++n;
    }
    return n;
}

int strcmp(const char* a, const char* b) {
    while (*a != '\0' && *a == *b) {
        ++a;
        ++b;
    }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}
