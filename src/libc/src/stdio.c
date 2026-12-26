/* stdio.c - printf/snprintf/puts/putsn over wasmos_console_write;
 * uses a stdio_emit_fn callback to share one format engine between
 * buffer (snprintf) and console (printf) outputs */
#include "stdio.h"
#include "string.h"
#include "wasmos/api.h"
#include "stdio_internal.h"

#include <stdint.h>

/* Output sink for snprintf: writes to a bounded buffer, always counts total. */
typedef struct {
    char* buffer;
    size_t size;
    size_t pos;
    size_t total; /* always incremented, even when pos >= size (like snprintf) */
} stdio_buffer_t;

/* Output sink for printf: batches chars into a 256-byte internal buf, flushes
 * to wasmos_console_write on full or at the end. */
typedef struct {
    char data[256];
    size_t len;
    size_t total;
    int error; /* negative on first failed console_write */
} stdio_console_t;

static void buffer_emit(void* ctx, char ch) {
    stdio_buffer_t* buffer = (stdio_buffer_t*)ctx;

    if (!buffer) {
        return;
    }
    if (buffer->buffer && buffer->size > 0 && buffer->pos + 1 < buffer->size) {
        buffer->buffer[buffer->pos] = ch;
    }
    buffer->pos++;
    buffer->total++;
}

static void console_flush(stdio_console_t* console) {
    if (!console || console->error < 0 || console->len == 0) {
        return;
    }
    console->error = putsn(console->data, console->len);
    console->len = 0;
}

static void console_emit(void* ctx, char ch) {
    stdio_console_t* console = (stdio_console_t*)ctx;

    if (!console || console->error < 0) {
        return;
    }
    if (console->len >= sizeof(console->data)) {
        console_flush(console);
        if (console->error < 0) {
            return;
        }
    }
    console->data[console->len++] = ch;
    console->total++;
}

static void emit_repeat(stdio_emit_fn emit, void* ctx, char ch, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        emit(ctx, ch);
    }
}

static void emit_string(stdio_emit_fn emit, void* ctx, const char* s, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        emit(ctx, s[i]);
    }
}

/* One parsed conversion specification. `precision` is -1 when none was given;
 * a negative `*` precision argument also means none, as ISO C specifies. */
typedef struct {
    size_t width;
    int precision;
    int left;       /* '-': pad on the right */
    int zero;       /* '0': pad numbers with zeros (ignored with '-' or a precision) */
    char sign_char; /* '+' or ' ' forced in front of a non-negative signed value, else 0 */
} stdio_spec_t;

/* Emit `body` (len bytes) behind an optional prefix (a sign, "0x") and pad the
 * whole field to spec->width. Zero padding goes between the prefix and the
 * body, space padding outside both. */
static void emit_field(stdio_emit_fn emit, void* ctx, const stdio_spec_t* spec, const char* prefix,
                       size_t prefix_len, size_t zeros, const char* body, size_t len) {
    size_t used = prefix_len + zeros + len;
    size_t pad = spec->width > used ? spec->width - used : 0;

    if (!spec->left && !spec->zero) {
        emit_repeat(emit, ctx, ' ', pad);
    }
    emit_string(emit, ctx, prefix, prefix_len);
    if (!spec->left && spec->zero) {
        emit_repeat(emit, ctx, '0', pad);
    }
    emit_repeat(emit, ctx, '0', zeros);
    emit_string(emit, ctx, body, len);
    if (spec->left) {
        emit_repeat(emit, ctx, ' ', pad);
    }
}

/* Widest integer the conversions handle. long is 32-bit on wasm32, so the whole
 * chain is long long: narrowing here silently truncated every %lld/%llx. */
static size_t utoa_base(unsigned long long value, unsigned int base, int uppercase, char* buffer,
                        size_t size) {
    static const char digits_lower[] = "0123456789abcdef";
    static const char digits_upper[] = "0123456789ABCDEF";
    const char* digits = uppercase ? digits_upper : digits_lower;
    size_t len = 0;

    if (!buffer || size == 0 || base < 2 || base > 16) {
        return 0;
    }

    do {
        if (len >= size) {
            return 0;
        }
        buffer[len++] = digits[value % base];
        value /= base;
    } while (value != 0);

    for (size_t i = 0; i < len / 2; ++i) {
        char tmp = buffer[i];
        buffer[i] = buffer[len - 1 - i];
        buffer[len - 1 - i] = tmp;
    }

    return len;
}

/* An integer conversion. A precision is the minimum digit count (zero-filled),
 * and a zero value with precision 0 prints no digits at all. */
static void format_integer(stdio_emit_fn emit, void* ctx, const stdio_spec_t* spec,
                           unsigned long long magnitude, int negative, unsigned int base,
                           int uppercase, const char* prefix, size_t prefix_len) {
    char digits[32];
    char head[4];
    size_t head_len = 0;
    size_t len = 0;
    size_t zeros = 0;
    stdio_spec_t field = *spec;

    if (!(spec->precision == 0 && magnitude == 0)) {
        len = utoa_base(magnitude, base, uppercase, digits, sizeof(digits));
    }
    if (spec->precision > 0 && (size_t)spec->precision > len) {
        zeros = (size_t)spec->precision - len;
    }
    if (negative) {
        head[head_len++] = '-';
    } else if (spec->sign_char) {
        head[head_len++] = spec->sign_char;
    }
    for (size_t i = 0; i < prefix_len && head_len < sizeof(head); ++i) {
        head[head_len++] = prefix[i];
    }
    if (spec->precision >= 0 || spec->left) {
        field.zero = 0;
    }
    emit_field(emit, ctx, &field, head, head_len, zeros, digits, len);
}

static void format_signed(stdio_emit_fn emit, void* ctx, const stdio_spec_t* spec,
                          long long value) {
    unsigned long long magnitude = (unsigned long long)value;
    int negative = 0;

    if (value < 0) {
        negative = 1;
        magnitude = (unsigned long long)(-(value + 1)) + 1ull;
    }
    format_integer(emit, ctx, spec, magnitude, negative, 10u, 0, "", 0);
}

/* %f: fixed-point with `precision` fractional digits (6 when none was given),
 * rounded half up on the decimal digits. The integer part is exact below 2^64;
 * a larger magnitude prints as its leading 19 digits followed by zeros, which
 * is the precision a double carries there anyway. NaN and infinities print as
 * "nan" and "inf". */
static void format_fixed(stdio_emit_fn emit, void* ctx, const stdio_spec_t* spec, double value,
                         int uppercase) {
    char body[64];
    size_t len = 0;
    char sign[1];
    size_t sign_len = 0;
    int precision = spec->precision < 0 ? 6 : spec->precision;
    stdio_spec_t field = *spec;
    unsigned long long whole;
    unsigned int trailing_zeros = 0;
    double frac;
    double scale = 1.0;

    if (precision > 17) {
        precision = 17;
    }
    if (value < 0.0 || (value == 0.0 && 1.0 / value < 0.0)) {
        sign[sign_len++] = '-';
        value = -value;
    } else if (spec->sign_char) {
        sign[sign_len++] = spec->sign_char;
    }
    if (value != value || value > 1.7976931348623157e308) {
        const char* word =
            value != value ? (uppercase ? "NAN" : "nan") : (uppercase ? "INF" : "inf");
        field.zero = 0;
        emit_field(emit, ctx, &field, sign, sign_len, 0, word, 3);
        return;
    }
    for (int i = 0; i < precision; ++i) {
        scale *= 10.0;
    }
    while (value >= 18446744073709551616.0) {
        value /= 10.0;
        trailing_zeros++;
    }
    whole = (unsigned long long)value;
    frac = (value - (double)whole) * scale + 0.5;
    if (trailing_zeros == 0 && frac >= scale) {
        whole++;
        frac -= scale;
    }
    len = utoa_base(whole, 10u, 0, body, sizeof(body));
    for (unsigned int i = 0; i < trailing_zeros && len < sizeof(body); ++i) {
        body[len++] = '0';
    }
    if (precision > 0 && len + 1u + (size_t)precision <= sizeof(body)) {
        unsigned long long f = trailing_zeros ? 0ull : (unsigned long long)frac;
        body[len++] = '.';
        for (int i = precision - 1; i >= 0; --i) {
            body[len + (size_t)i] = (char)('0' + (f % 10u));
            f /= 10u;
        }
        len += (size_t)precision;
    }
    if (spec->left) {
        field.zero = 0;
    }
    emit_field(emit, ctx, &field, sign, sign_len, 0, body, len);
}

int libc_vformat(stdio_emit_fn emit, void* ctx, const char* format, va_list args) {
    va_list ap;

    if (!emit || !format) {
        return -1;
    }

    va_copy(ap, args);
    while (*format) {
        stdio_spec_t spec = {0, -1, 0, 0, 0};
        int long_flag = 0;
        int short_flag = 0;

        if (*format != '%') {
            emit(ctx, *format++);
            continue;
        }

        format++;
        if (*format == '%') {
            emit(ctx, *format++);
            continue;
        }
        for (;;) {
            if (*format == '-') {
                spec.left = 1;
            } else if (*format == '0') {
                spec.zero = 1;
            } else if (*format == '+') {
                spec.sign_char = '+';
            } else if (*format == ' ') {
                if (spec.sign_char != '+') {
                    spec.sign_char = ' ';
                }
            } else {
                break;
            }
            format++;
        }
        if (*format == '*') {
            int w = va_arg(ap, int);
            if (w < 0) {
                spec.left = 1;
                w = -w;
            }
            spec.width = (size_t)w;
            format++;
        } else {
            while (*format >= '0' && *format <= '9') {
                spec.width = (spec.width * 10u) + (size_t)(*format - '0');
                format++;
            }
        }
        if (*format == '.') {
            format++;
            if (*format == '*') {
                int p = va_arg(ap, int);
                spec.precision = p < 0 ? -1 : p;
                format++;
            } else {
                spec.precision = 0;
                while (*format >= '0' && *format <= '9') {
                    spec.precision = (spec.precision * 10) + (*format - '0');
                    format++;
                }
            }
        }
        if (*format == 'l') {
            long_flag = 1;
            format++;
            if (*format == 'l') {
                long_flag = 2;
                format++;
            }
        } else if (*format == 'z') {
            long_flag = 1;
            format++;
        } else if (*format == 'h') {
            short_flag = 1;
            format++;
            if (*format == 'h') {
                short_flag = 2;
                format++;
            }
        }

        switch (*format) {
        case 'c': {
            char ch = (char)va_arg(ap, int);
            stdio_spec_t field = spec;
            field.zero = 0;
            emit_field(emit, ctx, &field, "", 0, 0, &ch, 1);
            break;
        }
        case 's': {
            const char* s = va_arg(ap, const char*);
            const char* out = s ? s : "(null)";
            /* A precision bounds how much of the string is READ, so a
             * non-terminated array of at least that many bytes is valid. */
            size_t len = spec.precision >= 0 ? strnlen(out, (size_t)spec.precision) : strlen(out);
            stdio_spec_t field = spec;
            field.zero = 0;
            emit_field(emit, ctx, &field, "", 0, 0, out, len);
            break;
        }
        case 'd':
        case 'i': {
            long long v;
            if (long_flag == 2) {
                v = va_arg(ap, long long);
            } else if (long_flag) {
                v = va_arg(ap, long);
            } else {
                v = va_arg(ap, int);
                if (short_flag == 2) {
                    v = (signed char)v;
                } else if (short_flag) {
                    v = (short)v;
                }
            }
            format_signed(emit, ctx, &spec, v);
            break;
        }
        case 'u':
        case 'x':
        case 'X':
        case 'o': {
            unsigned long long v;
            unsigned int base = *format == 'u' ? 10u : (*format == 'o' ? 8u : 16u);
            stdio_spec_t field = spec;
            field.sign_char = 0;
            if (long_flag == 2) {
                v = va_arg(ap, unsigned long long);
            } else if (long_flag) {
                v = va_arg(ap, unsigned long);
            } else {
                v = va_arg(ap, unsigned int);
                if (short_flag == 2) {
                    v = (unsigned char)v;
                } else if (short_flag) {
                    v = (unsigned short)v;
                }
            }
            format_integer(emit, ctx, &field, v, 0, base, *format == 'X', "", 0);
            break;
        }
        case 'p': {
            uintptr_t value = (uintptr_t)va_arg(ap, void*);
            stdio_spec_t field = spec;
            field.sign_char = 0;
            field.zero = 1;
            field.left = 0;
            format_integer(emit, ctx, &field, (unsigned long long)value, 0, 16u, 0, "0x", 2);
            break;
        }
        case 'f':
        case 'F':
            format_fixed(emit, ctx, &spec, va_arg(ap, double), *format == 'F');
            break;
        case '\0':
            va_end(ap);
            return -1;
        default:
            emit(ctx, '%');
            emit(ctx, *format);
            break;
        }

        if (*format) {
            format++;
        }
    }
    va_end(ap);
    return 0;
}

int putsn(const char* s, size_t len) {
    if (!s || len == 0 || len > 0x7FFFFFFFul) {
        return 0;
    }
    return wasmos_console_write(addr_cast(int32_t, s), (int32_t)len);
}

/* The string and its newline go out through printf's batching as one console
 * write. A line of up to 255 bytes, newline included, fits one console record
 * (VT_CONSOLE_RECORD_TEXT_MAX), so another writer's output cannot land inside
 * it or between the line and its '\n'. */
int puts(const char* s) {
    int rc = printf("%s\n", s);

    return rc < 0 ? rc : 0;
}

int vsnprintf(char* buffer, size_t size, const char* format, va_list args) {
    stdio_buffer_t out = {buffer, size, 0, 0};

    if (libc_vformat(buffer_emit, &out, format, args) < 0) {
        if (buffer && size > 0) {
            buffer[0] = '\0';
        }
        return -1;
    }

    if (buffer && size > 0) {
        size_t end = (out.pos < size) ? out.pos : (size - 1);
        buffer[end] = '\0';
    }
    return (int)out.total;
}

int snprintf(char* buffer, size_t size, const char* format, ...) {
    int rc;
    va_list args;

    va_start(args, format);
    rc = vsnprintf(buffer, size, format, args);
    va_end(args);
    return rc;
}

int vprintf(const char* format, va_list args) {
    stdio_console_t out = {{0}, 0, 0, 0};

    if (libc_vformat(console_emit, &out, format, args) < 0) {
        return -1;
    }
    console_flush(&out);
    if (out.error < 0) {
        return out.error;
    }
    return (int)out.total;
}

int printf(const char* format, ...) {
    int rc;
    va_list args;

    va_start(args, format);
    rc = vprintf(format, args);
    va_end(args);
    return rc;
}
