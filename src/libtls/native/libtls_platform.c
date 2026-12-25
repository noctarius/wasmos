/* libtls_platform.c - what mbedTLS calls of a C library, for libtls.wlp's
 * freestanding native payload, which links none (libtls_mbedtls_config.h).
 * The memory, string and character functions are libc's (src/libc/src/mem.c,
 * string.c, ctype.c, compiled into the payload); calloc and free are its
 * allocator, bound by the configuration's *_MACRO forms. */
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
