/* cli_path.c - see cli_path.h. */
#include "cli_path.h"

/* Apply the components of `src` to the absolute path out[0..*len): `.` and
 * empty components are skipped, `..` truncates to the previous '/', anything
 * else is appended. out[0] is always '/'. Returns -1 when a component does not
 * fit `cap` with its NUL. */
static int append_components(char* out, size_t* len, size_t cap, const char* src) {
    size_t i = 0;

    while (src[i] != '\0') {
        size_t start;
        size_t seg;

        while (src[i] == '/') {
            i++;
        }
        start = i;
        while (src[i] != '\0' && src[i] != '/') {
            i++;
        }
        seg = i - start;
        if (seg == 0 || (seg == 1 && src[start] == '.')) {
            continue;
        }
        if (seg == 2 && src[start] == '.' && src[start + 1] == '.') {
            while (*len > 1 && out[*len - 1] != '/') {
                (*len)--;
            }
            if (*len > 1) {
                (*len)--; /* the separator before the removed component */
            }
            continue;
        }
        /* A separator unless at the root, the component, and the NUL. */
        if ((*len > 1 ? 1u : 0u) + seg + 1u > cap - *len) {
            return -1;
        }
        if (*len > 1) {
            out[(*len)++] = '/';
        }
        for (size_t k = 0; k < seg; ++k) {
            out[(*len)++] = src[start + k];
        }
    }
    return 0;
}

int cli_path_join(const char* cwd, const char* path, char* out, size_t cap) {
    size_t len = 1;

    if (!out || cap < 2u) {
        if (out && cap > 0u) {
            out[0] = '\0';
        }
        return -1;
    }
    out[0] = '\0';
    if (!cwd || !path || cwd[0] != '/') {
        return -1;
    }
    out[0] = '/';
    if ((path[0] != '/' && append_components(out, &len, cap, cwd) != 0) ||
        append_components(out, &len, cap, path) != 0) {
        out[0] = '\0';
        return -1;
    }
    out[len] = '\0';
    return 0;
}
