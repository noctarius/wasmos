/* args.c - argument lists and command-line text (wasmos/args.h). */
#include "wasmos/args.h"

#include <stddef.h>

static int args_is_sep(char c) {
    return c == ' ' || c == '\t';
}

int32_t wasmos_args_from_text(const char* text, char* out, uint32_t cap) {
    uint32_t n = 0u;
    const char* p = text;

    if (!text) {
        return 0;
    }
    for (;;) {
        int in_arg = 0;
        while (args_is_sep(*p)) {
            ++p;
        }
        if (*p == '\0') {
            break;
        }
        while (*p != '\0' && !args_is_sep(*p)) {
            char c = *p++;
            in_arg = 1;
            if (c == '\'') {
                while (*p != '\'') {
                    if (*p == '\0') {
                        return WASMOS_ERR_ARGS_UNTERMINATED_QUOTE;
                    }
                    if (n >= cap) {
                        return WASMOS_ERR_ARGS_TOO_LONG;
                    }
                    out[n++] = *p++;
                }
                ++p;
                continue;
            }
            if (c == '"') {
                while (*p != '"') {
                    char q = *p++;
                    if (q == '\0') {
                        return WASMOS_ERR_ARGS_UNTERMINATED_QUOTE;
                    }
                    if (q == '\\' && (*p == '"' || *p == '\\')) {
                        q = *p++;
                    }
                    if (n >= cap) {
                        return WASMOS_ERR_ARGS_TOO_LONG;
                    }
                    out[n++] = q;
                }
                ++p;
                continue;
            }
            if (c == '\\' && *p != '\0') {
                c = *p++;
            }
            if (n >= cap) {
                return WASMOS_ERR_ARGS_TOO_LONG;
            }
            out[n++] = c;
        }
        if (in_arg) {
            if (n >= cap) {
                return WASMOS_ERR_ARGS_TOO_LONG;
            }
            out[n++] = '\0';
        }
    }
    return (int32_t)n;
}

/* Whether `arg` must be quoted to read back as itself. */
static int args_needs_quotes(const char* arg) {
    const char* p = arg;
    if (*p == '\0') {
        return 1;
    }
    for (; *p != '\0'; ++p) {
        if (args_is_sep(*p) || *p == '"' || *p == '\'' || *p == '\\') {
            return 1;
        }
    }
    return 0;
}

int32_t wasmos_args_quote_append(char* out, uint32_t cap, uint32_t len, const char* arg) {
    uint32_t need;
    uint32_t n = len;
    int quote;
    const char* p;

    if (!out || !arg || cap == 0u || len >= cap) {
        return WASMOS_ERR_ARGS_TOO_LONG;
    }
    quote = args_needs_quotes(arg);
    need = (len > 0u ? 1u : 0u) + (quote ? 2u : 0u);
    for (p = arg; *p != '\0'; ++p) {
        need += (quote && (*p == '"' || *p == '\\')) ? 2u : 1u;
    }
    /* The text and its NUL must fit. */
    if (need >= cap - len) {
        return WASMOS_ERR_ARGS_TOO_LONG;
    }
    if (len > 0u) {
        out[n++] = ' ';
    }
    if (quote) {
        out[n++] = '"';
    }
    for (p = arg; *p != '\0'; ++p) {
        if (quote && (*p == '"' || *p == '\\')) {
            out[n++] = '\\';
        }
        out[n++] = *p;
    }
    if (quote) {
        out[n++] = '"';
    }
    out[n] = '\0';
    return (int32_t)n;
}

int32_t wasmos_args_to_text(const char* list, uint32_t list_len, char* out, uint32_t cap) {
    uint32_t i = 0u;
    int32_t len = 0;

    if (!out || cap == 0u) {
        return WASMOS_ERR_ARGS_TOO_LONG;
    }
    out[0] = '\0';
    while (i < list_len) {
        const char* arg = &list[i];
        uint32_t end = i;
        while (end < list_len && list[end] != '\0') {
            ++end;
        }
        if (end == list_len) {
            /* An argument without its NUL is not part of the list. */
            break;
        }
        len = wasmos_args_quote_append(out, cap, (uint32_t)len, arg);
        if (len < 0) {
            return len;
        }
        i = end + 1u;
    }
    return len;
}
