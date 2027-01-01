/* pm_sysfs_format.c - see pm_sysfs_format.h. */

#include "pm_sysfs_format.h"

#include "string.h"
#include "wasmos_driver_abi.h"

static const char* const k_service_attr[PMSYS_SERVICE_ATTR_COUNT] = {
    0,
    "pid",
    "endpoint",
    "classes",
};

static const char* const k_proc_attr[PMSYS_PROC_ATTR_COUNT] = {
    0,
    "name",
    "state",
    "runtime",
    "memory",
    "ipc",
    "ring",
    "host",
    "dispatches",
};

const char* pmsys_service_attr_name(uint32_t attr) {
    return attr < PMSYS_SERVICE_ATTR_COUNT ? k_service_attr[attr] : 0;
}

const char* pmsys_proc_attr_name(uint32_t attr) {
    return attr < PMSYS_PROC_ATTR_COUNT ? k_proc_attr[attr] : 0;
}

int pmsys_escape_name(const char* name, char* out, uint32_t cap) {
    uint32_t n = 0;

    if (!name || !out || cap == 0) {
        return -1;
    }
    for (uint32_t i = 0; name[i] != '\0'; ++i) {
        const char* esc = name[i] == '%' ? "%25" : name[i] == '/' ? "%2F" : 0;
        uint32_t len = esc ? 3u : 1u;
        if (n + len >= cap) {
            out[0] = '\0';
            return -1;
        }
        if (esc) {
            out[n] = esc[0];
            out[n + 1] = esc[1];
            out[n + 2] = esc[2];
        } else {
            out[n] = name[i];
        }
        n += len;
    }
    out[n] = '\0';
    return (int)n;
}

int pmsys_put_entry(uint8_t* out, uint32_t cap, uint32_t* pos, uint64_t parent_token,
                    uint64_t token, uint8_t kind, const char* name, uint32_t name_len,
                    const char* target, uint32_t target_len) {
    wasmos_sysfs_entry_t e = {0};
    uint32_t at = 0;

    if (!out || !pos || (name_len && !name) || (target_len && !target) || name_len > 0xFFFFu ||
        target_len > 0xFFFFu) {
        return -1;
    }
    at = *pos;
    if (at > cap || (uint64_t)sizeof(e) + name_len + target_len > (uint64_t)(cap - at)) {
        return -1;
    }
    e.parent_token = parent_token;
    e.token = token;
    e.kind = kind;
    e.flags = 0;
    e.name_len = (uint16_t)name_len;
    e.target_len = (uint16_t)target_len;
    e.reserved = 0;
    /* Entries are packed without padding, so the header is copied rather
     * than stored through a pointer that may be misaligned. */
    memcpy(out + at, &e, sizeof(e));
    at += (uint32_t)sizeof(e);
    for (uint32_t i = 0; i < name_len; ++i) {
        out[at++] = (uint8_t)name[i];
    }
    for (uint32_t i = 0; i < target_len; ++i) {
        out[at++] = (uint8_t)target[i];
    }
    *pos = at;
    return 0;
}

/* Values of process_state_t (process.h), which this file does not include so
 * that it builds without the kernel's process headers. */
const char* pmsys_state_name(uint32_t state) {
    switch (state) {
    case 1:
        return "ready";
    case 2:
        return "running";
    case 3:
        return "blocked";
    case 4:
        return "zombie";
    case 7:
        return "starting";
    default:
        return "unknown";
    }
}

int pmsys_put_line(char* out, uint32_t cap, uint32_t* pos, const char* text, uint32_t len) {
    uint32_t at = 0;

    if (!out || !pos || (len && !text)) {
        return -1;
    }
    at = *pos;
    if (at > cap || (uint64_t)len + 1u > (uint64_t)(cap - at)) {
        return -1;
    }
    for (uint32_t i = 0; i < len; ++i) {
        out[at++] = text[i];
    }
    out[at++] = '\n';
    *pos = at;
    return 0;
}

uint32_t pmsys_u32_text(uint32_t value, char out[10]) {
    char digits[10];
    uint32_t n = 0;
    do {
        digits[n++] = (char)('0' + (value % 10u));
        value /= 10u;
    } while (value != 0u);
    for (uint32_t i = 0; i < n; ++i) {
        out[i] = digits[n - 1u - i];
    }
    return n;
}

int pmsys_put_u64_line(char* out, uint32_t cap, uint32_t* pos, uint64_t value) {
    char digits[20];
    char text[20];
    uint32_t n = 0;

    do {
        digits[n++] = (char)('0' + (value % 10u));
        value /= 10u;
    } while (value != 0u);
    for (uint32_t i = 0; i < n; ++i) {
        text[i] = digits[n - 1u - i];
    }
    return pmsys_put_line(out, cap, pos, text, n);
}
