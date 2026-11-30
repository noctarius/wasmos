/* strings.h - the POSIX case-insensitive comparisons. */
#ifndef WASMOS_LIBC_STRINGS_H
#define WASMOS_LIBC_STRINGS_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ASCII case folding only; bytes above 0x7F compare as themselves. Both are
 * also declared in string.h. */
int strcasecmp(const char* lhs, const char* rhs);
int strncasecmp(const char* lhs, const char* rhs, size_t count);

#ifdef __cplusplus
}
#endif

#endif
