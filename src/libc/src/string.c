/* string.c - minimal C string library for WASM user space. The memory
 * functions (memcpy, memmove, memset, memcmp) are in mem.c, which native
 * payloads compile too. */
#include "string.h"
#include "ctype.h"
#include <stdint.h>

size_t strlen(const char* s) {
    size_t len = 0;

    if (!s) {
        return 0;
    }
    while (s[len] != '\0') {
        len++;
    }
    return len;
}

size_t strnlen(const char* s, size_t max_len) {
    size_t len = 0;

    if (!s) {
        return 0;
    }
    while (len < max_len && s[len] != '\0') {
        len++;
    }
    return len;
}

int strcmp(const char* lhs, const char* rhs) {
    size_t i = 0;

    if (lhs == rhs) {
        return 0;
    }
    if (!lhs) {
        return -1;
    }
    if (!rhs) {
        return 1;
    }
    while (lhs[i] && rhs[i]) {
        if (lhs[i] != rhs[i]) {
            return (int)(unsigned char)lhs[i] - (int)(unsigned char)rhs[i];
        }
        i++;
    }
    return (int)(unsigned char)lhs[i] - (int)(unsigned char)rhs[i];
}

int strncmp(const char* lhs, const char* rhs, size_t count) {
    if (count == 0 || lhs == rhs) {
        return 0;
    }
    if (!lhs) {
        return -1;
    }
    if (!rhs) {
        return 1;
    }
    for (size_t i = 0; i < count; ++i) {
        if (lhs[i] != rhs[i] || lhs[i] == '\0' || rhs[i] == '\0') {
            return (int)(unsigned char)lhs[i] - (int)(unsigned char)rhs[i];
        }
    }
    return 0;
}

int strcasecmp(const char* lhs, const char* rhs) {
    size_t i = 0;

    if (lhs == rhs) {
        return 0;
    }
    if (!lhs) {
        return -1;
    }
    if (!rhs) {
        return 1;
    }
    for (;;) {
        unsigned char a = (unsigned char)tolower((unsigned char)lhs[i]);
        unsigned char b = (unsigned char)tolower((unsigned char)rhs[i]);
        if (a != b || a == '\0' || b == '\0') {
            return (int)a - (int)b;
        }
        i++;
    }
}

int strncasecmp(const char* lhs, const char* rhs, size_t count) {
    if (count == 0 || lhs == rhs) {
        return 0;
    }
    if (!lhs) {
        return -1;
    }
    if (!rhs) {
        return 1;
    }
    for (size_t i = 0; i < count; ++i) {
        unsigned char a = (unsigned char)tolower((unsigned char)lhs[i]);
        unsigned char b = (unsigned char)tolower((unsigned char)rhs[i]);
        if (a != b || a == '\0') {
            return (int)a - (int)b;
        }
    }
    return 0;
}

char* strcpy(char* dest, const char* src) {
    size_t i = 0;

    if (!dest || !src) {
        return dest;
    }
    do {
        dest[i] = src[i];
    } while (src[i++] != '\0');
    return dest;
}

char* strncpy(char* dest, const char* src, size_t count) {
    size_t i = 0;

    if (!dest || !src) {
        return dest;
    }
    while (i < count && src[i] != '\0') {
        dest[i] = src[i];
        i++;
    }
    while (i < count) {
        dest[i++] = '\0';
    }
    return dest;
}

int str_copy_bytes(char* dst, size_t dst_len, const uint8_t* src, size_t src_len) {
    size_t i = 0;

    if (!dst || !src || dst_len == 0 || src_len == 0 || src_len >= dst_len) {
        return -1;
    }
    for (i = 0; i < src_len; ++i) {
        dst[i] = (char)src[i];
    }
    dst[src_len] = '\0';
    return 0;
}

size_t str_copy(char* dst, size_t dst_len, const char* src) {
    size_t i = 0;

    if (!dst || dst_len == 0) {
        return 0;
    }
    if (!src) {
        dst[0] = '\0';
        return 0;
    }
    while (i + 1 < dst_len && src[i] != '\0') {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
    return i;
}

char* strchr(const char* s, int ch) {
    char needle = (char)ch;

    if (!s) {
        return 0;
    }
    for (;;) {
        if (*s == needle) {
            return (char*)s;
        }
        if (*s == '\0') {
            break;
        }
        s++;
    }
    return 0;
}

char* strrchr(const char* s, int ch) {
    const char* last = 0;
    char needle = (char)ch;

    if (!s) {
        return 0;
    }
    for (;;) {
        if (*s == needle) {
            last = s;
        }
        if (*s == '\0') {
            break;
        }
        s++;
    }
    return (char*)last;
}

void* memchr(const void* s, int ch, size_t count) {
    const unsigned char* p = (const unsigned char*)s;
    unsigned char needle = (unsigned char)ch;

    if (!p) {
        return 0;
    }
    for (size_t i = 0; i < count; ++i) {
        if (p[i] == needle) {
            return (void*)(p + i);
        }
    }
    return 0;
}

char* strstr(const char* haystack, const char* needle) {
    if (!haystack || !needle) {
        return 0;
    }
    if (needle[0] == '\0') {
        return (char*)haystack;
    }
    for (; *haystack != '\0'; haystack++) {
        const char* h = haystack;
        const char* n = needle;
        while (*h != '\0' && *n != '\0' && *h == *n) {
            h++;
            n++;
        }
        if (*n == '\0') {
            return (char*)haystack;
        }
    }
    return 0;
}

int timingsafe_bcmp(const void* lhs, const void* rhs, size_t count) {
    const unsigned char* a = (const unsigned char*)lhs;
    const unsigned char* b = (const unsigned char*)rhs;
    /* Every byte's difference is ORed in; the volatile accumulator keeps the
     * compiler from ending the loop at the first nonzero one. */
    volatile unsigned char diff = 0;
    for (size_t i = 0; i < count; ++i) {
        diff = (unsigned char)(diff | (a[i] ^ b[i]));
    }
    return diff != 0;
}

int timingsafe_memcmp(const void* lhs, const void* rhs, size_t count) {
    const unsigned char* a = (const unsigned char*)lhs;
    const unsigned char* b = (const unsigned char*)rhs;
    /* Per byte, lt and gt are -1 when a < b, resp. a > b, else 0 (the sign of
     * a difference of two bytes, shifted down). The first byte that differs
     * sets `done`, which masks out every later byte's verdict. */
    volatile int result = 0;
    volatile int done = 0;
    for (size_t i = 0; i < count; ++i) {
        int lt = ((int)a[i] - (int)b[i]) >> 8;
        int gt = ((int)b[i] - (int)a[i]) >> 8;
        int cmp = lt - gt;
        result = result | (cmp & ~done);
        done = done | lt | gt;
    }
    return result;
}
