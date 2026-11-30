/* scanf.c - the scan engine behind sscanf/vsscanf (here) and fscanf/vfscanf
 * (unistd.c, over a FILE source). */
#include "stdio.h"
#include "string.h"
#include "stdio_internal.h"

#include <stdint.h>

/* A wrapper that remembers whether the last byte was pushed back and counts
 * bytes consumed, for %n. */
typedef struct {
    const libc_scan_source_t* src;
    int pending; /* pushed-back byte, or -2 when none */
    long consumed;
} scan_in_t;

static int scan_get(scan_in_t* in) {
    int ch;
    if (in->pending != -2) {
        ch = in->pending;
        in->pending = -2;
    } else {
        ch = in->src->get(in->src->ctx);
    }
    if (ch >= 0) {
        in->consumed++;
    }
    return ch;
}

static void scan_unget(scan_in_t* in, int ch) {
    if (ch < 0) {
        return;
    }
    in->pending = ch;
    in->consumed--;
}

static int scan_is_space(int ch) {
    return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\v' || ch == '\f';
}

static int scan_digit(int ch, unsigned int base) {
    int v;
    if (ch >= '0' && ch <= '9') {
        v = ch - '0';
    } else if (ch >= 'a' && ch <= 'f') {
        v = ch - 'a' + 10;
    } else if (ch >= 'A' && ch <= 'F') {
        v = ch - 'A' + 10;
    } else {
        return -1;
    }
    return (unsigned int)v < base ? v : -1;
}

/* Skip whitespace; returns the first non-space byte (consumed) or -1. */
static int scan_skip_space(scan_in_t* in) {
    int ch;
    do {
        ch = scan_get(in);
    } while (ch >= 0 && scan_is_space(ch));
    return ch;
}

/* Parse an integer of at most `width` bytes (0 = unbounded). base 0 detects a
 * 0x/0X (16) or 0 (8) prefix as %i does; base 16 accepts an optional 0x.
 * Returns 1 with *out set, 0 on a matching failure, -1 when input ended before
 * any byte of the field. The value wraps modulo 2^64, as strtoull's overflow is
 * not reported here either. */
static int scan_integer(scan_in_t* in, size_t width, unsigned int base, unsigned long long* out,
                        int* out_negative) {
    size_t used = 0;
    int negative = 0;
    int digits = 0;
    unsigned long long value = 0;
    int ch = scan_skip_space(in);

    if (ch < 0) {
        return -1;
    }
    if (width == 0) {
        width = (size_t)-1;
    }
    if (ch == '-' || ch == '+') {
        negative = ch == '-';
        used++;
        if (used >= width) {
            return 0;
        }
        ch = scan_get(in);
    }
    if ((base == 0 || base == 16) && ch == '0') {
        used++;
        digits = 1; /* a lone "0" is a complete number */
        if (used < width) {
            int next = scan_get(in);
            if (next == 'x' || next == 'X') {
                used++;
                base = 16;
                digits = 0;
                ch = used < width ? scan_get(in) : -1;
            } else {
                if (base == 0) {
                    base = 8;
                }
                ch = next;
            }
        } else {
            ch = -1;
        }
    } else if (base == 0) {
        base = 10;
    }
    while (used < width && ch >= 0) {
        int d = scan_digit(ch, base);
        if (d < 0) {
            break;
        }
        value = value * base + (unsigned long long)d;
        digits++;
        used++;
        ch = used < width ? scan_get(in) : -1;
    }
    scan_unget(in, ch);
    if (digits == 0) {
        return 0;
    }
    *out = value;
    *out_negative = negative;
    return 1;
}

static void scan_store_signed(void* dst, int length, long long value) {
    if (length == 2) {
        *(long long*)dst = value;
    } else if (length == 1) {
        *(long*)dst = (long)value;
    } else if (length == -1) {
        *(short*)dst = (short)value;
    } else if (length == -2) {
        *(signed char*)dst = (signed char)value;
    } else {
        *(int*)dst = (int)value;
    }
}

static void scan_store_unsigned(void* dst, int length, unsigned long long value) {
    if (length == 2) {
        *(unsigned long long*)dst = value;
    } else if (length == 1) {
        *(unsigned long*)dst = (unsigned long)value;
    } else if (length == -1) {
        *(unsigned short*)dst = (unsigned short)value;
    } else if (length == -2) {
        *(unsigned char*)dst = (unsigned char)value;
    } else {
        *(unsigned int*)dst = (unsigned int)value;
    }
}

int libc_vscan(const libc_scan_source_t* src, const char* format, va_list args) {
    scan_in_t in = {src, -2, 0};
    int assigned = 0;
    int converted_any = 0;
    va_list ap;

    if (!src || !src->get || !format) {
        return EOF;
    }
    va_copy(ap, args);
    while (*format) {
        size_t width = 0;
        int suppress = 0;
        int length = 0;
        char conv;

        if (scan_is_space((unsigned char)*format)) {
            int ch = scan_skip_space(&in);
            scan_unget(&in, ch);
            while (scan_is_space((unsigned char)*format)) {
                format++;
            }
            continue;
        }
        if (*format != '%' || format[1] == '%') {
            int ch;
            if (*format == '%') {
                format++;
                ch = scan_skip_space(&in);
            } else {
                ch = scan_get(&in);
            }
            if (ch < 0) {
                goto input_failure;
            }
            if (ch != (unsigned char)*format) {
                scan_unget(&in, ch);
                goto done;
            }
            format++;
            continue;
        }

        format++;
        if (*format == '*') {
            suppress = 1;
            format++;
        }
        while (*format >= '0' && *format <= '9') {
            width = width * 10u + (size_t)(*format - '0');
            format++;
        }
        if (*format == 'h') {
            length = -1;
            format++;
            if (*format == 'h') {
                length = -2;
                format++;
            }
        } else if (*format == 'l') {
            length = 1;
            format++;
            if (*format == 'l') {
                length = 2;
                format++;
            }
        } else if (*format == 'z') {
            length = 1;
            format++;
        }
        conv = *format;
        if (conv == '\0') {
            goto done;
        }
        format++;

        switch (conv) {
        case 'd':
        case 'i':
        case 'u':
        case 'x':
        case 'X':
        case 'o': {
            unsigned int base = conv == 'i' ? 0u
                                            : (conv == 'o'                    ? 8u
                                               : (conv == 'x' || conv == 'X') ? 16u
                                                                              : 10u);
            unsigned long long value = 0;
            int negative = 0;
            int rc = scan_integer(&in, width, base, &value, &negative);
            if (rc < 0) {
                goto input_failure;
            }
            if (rc == 0) {
                goto done;
            }
            converted_any = 1;
            if (!suppress) {
                void* dst = va_arg(ap, void*);
                if (conv == 'd' || conv == 'i') {
                    long long v = negative ? -(long long)value : (long long)value;
                    scan_store_signed(dst, length, v);
                } else {
                    scan_store_unsigned(
                        dst, length, negative ? (unsigned long long)(-(long long)value) : value);
                }
                assigned++;
            }
            break;
        }
        case 'c': {
            char* dst = suppress ? NULL : va_arg(ap, char*);
            size_t n = width ? width : 1u;
            for (size_t i = 0; i < n; ++i) {
                int ch = scan_get(&in);
                if (ch < 0) {
                    if (i == 0) {
                        goto input_failure;
                    }
                    goto done;
                }
                if (dst) {
                    dst[i] = (char)ch;
                }
            }
            converted_any = 1;
            if (!suppress) {
                assigned++;
            }
            break;
        }
        case 's':
        case '[': {
            /* A scanset is the bytes between '[' and the closing ']'; a leading
             * '^' negates it and a ']' right after the opening (or after '^') is
             * a member. Ranges ("a-z") are not interpreted: '-' is a literal
             * member, which ISO C leaves implementation-defined. */
            unsigned char set[256];
            char* dst = suppress ? NULL : va_arg(ap, char*);
            size_t n = 0;
            int ch;
            if (conv == '[') {
                int negate = 0;
                memset(set, 0, sizeof(set));
                if (*format == '^') {
                    negate = 1;
                    format++;
                }
                if (*format == ']') {
                    set[(unsigned char)']'] = 1;
                    format++;
                }
                while (*format && *format != ']') {
                    set[(unsigned char)*format] = 1;
                    format++;
                }
                if (*format == ']') {
                    format++;
                }
                if (negate) {
                    for (size_t i = 0; i < sizeof(set); ++i) {
                        set[i] = (unsigned char)!set[i];
                    }
                }
                ch = scan_get(&in);
            } else {
                ch = scan_skip_space(&in);
            }
            if (ch < 0) {
                goto input_failure;
            }
            while (ch >= 0 && (width == 0 || n < width)) {
                int member = conv == 's' ? !scan_is_space(ch) : set[(unsigned char)ch];
                if (!member) {
                    break;
                }
                if (dst) {
                    dst[n] = (char)ch;
                }
                n++;
                ch = (width == 0 || n < width) ? scan_get(&in) : -3;
            }
            if (ch >= 0) {
                scan_unget(&in, ch);
            }
            if (n == 0) {
                goto done;
            }
            if (dst) {
                dst[n] = '\0';
                assigned++;
            }
            converted_any = 1;
            break;
        }
        case 'n':
            if (!suppress) {
                scan_store_signed(va_arg(ap, void*), length, in.consumed);
            }
            break;
        default:
            goto done;
        }
    }
done:
    va_end(ap);
    if (in.pending >= 0 && src->unget) {
        src->unget(src->ctx, in.pending);
    }
    return assigned;
input_failure:
    va_end(ap);
    return (assigned == 0 && !converted_any) ? EOF : assigned;
}

typedef struct {
    const char* s;
} scan_string_t;

static int string_get(void* ctx) {
    scan_string_t* str = (scan_string_t*)ctx;
    if (*str->s == '\0') {
        return -1;
    }
    return (unsigned char)*str->s++;
}

static void string_unget(void* ctx, int ch) {
    scan_string_t* str = (scan_string_t*)ctx;
    (void)ch;
    str->s--;
}

int vsscanf(const char* s, const char* format, va_list args) {
    scan_string_t str = {s};
    libc_scan_source_t src = {string_get, string_unget, &str};
    if (!s) {
        return EOF;
    }
    return libc_vscan(&src, format, args);
}

int sscanf(const char* s, const char* format, ...) {
    int rc;
    va_list args;

    va_start(args, format);
    rc = vsscanf(s, format, args);
    va_end(args);
    return rc;
}
