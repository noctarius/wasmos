/* device_manager_rules.c - parse device-manager rule config files into state
 * tables; four rule kinds: always_spawn, block_fs, pci_match, acpi_match */
#include "string.h"
#include "wasmos/libsys_string.h"
#include "device_manager_rules.h"

/* Copy one line from text, strip inline comments (respecting quotes),
 * trim trailing whitespace; returns -1 if buf is too small. */
static int copy_rule_line(const char* line, char* out, uint32_t out_len) {
    uint32_t n = 0;
    uint8_t in_quote = 0;
    if (!line || !out || out_len < 2u) {
        return -1;
    }
    while (line[n] && line[n] != '\n' && n + 1u < out_len) {
        out[n] = line[n];
        n++;
    }
    /* A line that does not fit REFUSES. Truncating it does not produce a smaller
     * rule: a rule is a conjunction of matchers, so cutting the tail REMOVES
     * conditions, and a line whose RUN+= survives while its ATTR{partlabel} is
     * cut becomes a rule that spawns a filesystem on every partition present.
     * The parse would succeed, the rule would look written, and the mount would
     * land on whichever volume published first. */
    if (line[n] != '\0' && line[n] != '\n') {
        return -1;
    }
    out[n] = '\0';
    for (uint32_t i = 0; out[i] != '\0'; ++i) {
        if (out[i] == '"') {
            in_quote = (uint8_t)!in_quote;
            continue;
        }
        if (!in_quote && out[i] == '#') {
            out[i] = '\0';
            break;
        }
    }
    wasmos_sys_trim_right(out);
    return 0;
}

/* Consume the next comma-separated token from *cursor (modifies the buffer
 * in-place by NUL-terminating after the token); respects double-quoted fields.
 * Returns pointer to the token or NULL when exhausted. */
static char* next_csv_token(char** cursor) {
    char* start = 0;
    char* p = 0;
    uint8_t in_quote = 0;
    if (!cursor || !*cursor) {
        return 0;
    }
    p = *cursor;
    while (*p && wasmos_sys_is_space(*p)) {
        p++;
    }
    if (!*p) {
        *cursor = p;
        return 0;
    }
    start = p;
    while (*p) {
        if (*p == '"') {
            in_quote = (uint8_t)!in_quote;
            p++;
            continue;
        }
        if (!in_quote && *p == ',') {
            *p = '\0';
            p++;
            break;
        }
        p++;
    }
    *cursor = p;
    wasmos_sys_trim_right(start);
    return start;
}

/* Match token against "KEY OP \"value\"" and copy the quoted value into out.
 * Returns 0 on match, -1 if the token doesn't start with key+op or the
 * value is not properly quoted / too long. */
static int extract_op_value(const char* token, const char* key, const char* op, char* out,
                            uint32_t out_len) {
    const char* p = token;
    uint32_t key_len = 0;
    uint32_t op_len = 0;
    uint32_t n = 0;
    if (!token || !key || !op || !out || out_len < 2u) {
        return -1;
    }
    while (key[key_len]) {
        key_len++;
    }
    while (op[op_len]) {
        op_len++;
    }
    for (uint32_t i = 0; i < key_len; ++i) {
        if (p[i] != key[i]) {
            return -1;
        }
    }
    p += key_len;
    for (uint32_t i = 0; i < op_len; ++i) {
        if (p[i] != op[i]) {
            return -1;
        }
    }
    p += op_len;
    while (*p && wasmos_sys_is_space(*p)) {
        p++;
    }
    if (*p != '"') {
        return -1;
    }
    p++;
    while (p[n] && p[n] != '"') {
        n++;
    }
    if (p[n] != '"' || n + 1u >= out_len) {
        return -1;
    }
    for (uint32_t i = 0; i < n; ++i) {
        out[i] = p[i];
    }
    out[n] = '\0';
    return 0;
}

uint16_t dm_rules_count_active(const char* text) {
    uint16_t count = 0;
    uint8_t saw_non_space = 0;
    uint8_t line_comment = 0;
    if (!text) {
        return 0;
    }
    for (int32_t i = 0;; ++i) {
        char c = text[i];
        if (c == '\0' || c == '\n') {
            if (saw_non_space && !line_comment) {
                count++;
            }
            saw_non_space = 0;
            line_comment = 0;
            if (c == '\0') {
                break;
            }
            continue;
        }
        if (!saw_non_space && wasmos_sys_is_space(c)) {
            continue;
        }
        if (!saw_non_space && c == '#') {
            line_comment = 1;
            saw_non_space = 1;
            continue;
        }
        if (!saw_non_space) {
            saw_non_space = 1;
        }
    }
    return count;
}

static int parse_u8_hex(const char* s, uint8_t* out) {
    uint32_t i = 0;
    uint32_t v = 0;
    if (!s || !out || s[0] == '\0') {
        return -1;
    }
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        i = 2;
    }
    for (; s[i] != '\0'; ++i) {
        char c = s[i];
        uint8_t n = 0;
        if (c >= '0' && c <= '9') {
            n = (uint8_t)(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            n = (uint8_t)(10 + c - 'a');
        } else if (c >= 'A' && c <= 'F') {
            n = (uint8_t)(10 + c - 'A');
        } else {
            return -1;
        }
        v = (v << 4) | n;
        if (v > 0xFFu) {
            return -1;
        }
    }
    *out = (uint8_t)v;
    return 0;
}

static int parse_u16_hex(const char* s, uint16_t* out) {
    uint32_t i = 0;
    uint32_t v = 0;
    if (!s || !out || s[0] == '\0') {
        return -1;
    }
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        i = 2;
    }
    for (; s[i] != '\0'; ++i) {
        char c = s[i];
        uint8_t n = 0;
        if (c >= '0' && c <= '9') {
            n = (uint8_t)(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            n = (uint8_t)(10 + c - 'a');
        } else if (c >= 'A' && c <= 'F') {
            n = (uint8_t)(10 + c - 'A');
        } else {
            return -1;
        }
        v = (v << 4) | n;
        if (v > 0xFFFFu) {
            return -1;
        }
    }
    *out = (uint16_t)v;
    return 0;
}

/* One hex nibble, or -1. */
static int hex_nibble(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

/* Parse the canonical text form of a GUID into the 16 RAW bytes a GPT stores.
 *
 * GPT writes a GUID MIXED-ENDIAN: the first three fields are little-endian and
 * the last two are byte order as written. So the text
 * `C12A7328-F81F-11D2-BA4B-00A0C93EC93B` is on disk as
 * `28 73 2A C1 1F F8 D2 11 BA 4B 00 A0 C9 3E C9 3B` -- the first three groups
 * reversed, the last two not.
 *
 * Converting HERE, once, at rule-load time is what lets matching be a 16-byte
 * memcmp against the bytes the descriptor carries verbatim. Doing it the other
 * way -- formatting the descriptor's bytes back into text per comparison --
 * would put an encoding step on every match and invite exactly the endianness
 * mistake this function exists to contain. A rule whose GUID is wrong in either
 * direction parses cleanly and then never matches, which is a miserable thing to
 * debug, so the form is validated strictly: 36 characters, hyphens in the four
 * canonical places, hex everywhere else.
 *
 * Returns 0 on success. */
static int parse_guid(const char* s, uint8_t* out) {
    /* Byte i of the output comes from hex pair GUID_ORDER[i] of the text, counted
     * left to right ignoring hyphens. The first three groups are reversed. */
    static const uint8_t GUID_ORDER[16] = {
        3,
        2,
        1,
        0, /* time_low, little-endian */
        5,
        4, /* time_mid, little-endian */
        7,
        6, /* time_hi_and_version, little-endian */
        8,
        9, /* clock_seq, as written */
        10,
        11,
        12,
        13,
        14,
        15 /* node, as written */
    };
    char hex[32];
    uint32_t n = 0;
    uint32_t i = 0;
    if (!s || !out) {
        return -1;
    }
    for (i = 0; s[i] != '\0'; ++i) {
        if (i == 8u || i == 13u || i == 18u || i == 23u) {
            if (s[i] != '-') {
                return -1;
            }
            continue;
        }
        if (i >= 36u || n >= sizeof(hex)) {
            return -1;
        }
        if (hex_nibble(s[i]) < 0) {
            return -1;
        }
        hex[n++] = s[i];
    }
    if (i != 36u || n != 32u) {
        return -1;
    }
    for (i = 0; i < 16u; ++i) {
        const uint32_t src = (uint32_t)GUID_ORDER[i] * 2u;
        out[i] = (uint8_t)((hex_nibble(hex[src]) << 4) | hex_nibble(hex[src + 1u]));
    }
    return 0;
}

/* A VOLUME's identity from its rule spelling, into `out` zero-padded to
 * VOLUME_DESCRIPTOR_UUID_MAX.
 *
 * Deliberately not parse_guid. A volume uuid is not a GPT GUID: it is whatever
 * bytes the FILESYSTEM stores, and no format defines them as a GUID's
 * mixed-endian fields. WFS keeps sixteen opaque bytes and mkfs_wfs both takes
 * and prints them in order; FAT's whole notion of identity is a four-byte volume
 * serial. Reading either through GUID order reverses the first eight bytes, and
 * the rule then parses cleanly and never matches -- the failure mode parse_guid's
 * own comment calls miserable to debug.
 *
 * So: hex pairs in order, hyphens ignored wherever they fall, since the
 * canonical grouping is presentation and a uuid gets pasted from a formatter's
 * report as readily as from its argument. Width is the FORMAT's, one to
 * VOLUME_DESCRIPTOR_UUID_MAX bytes; the remainder stays zero, matching how a
 * descriptor pads a short identity, so the comparison can be full width.
 *
 * Returns 0 on success. */
int dm_parse_volume_uuid(const char* s, uint8_t* out) {
    uint32_t n = 0;
    uint32_t i = 0;
    int hi = -1;

    if (!s || !out) {
        return -1;
    }
    for (i = 0; i < (uint32_t)VOLUME_DESCRIPTOR_UUID_MAX; ++i) {
        out[i] = 0;
    }
    for (i = 0; s[i] != '\0'; ++i) {
        int nib;
        if (s[i] == '-') {
            continue;
        }
        nib = hex_nibble(s[i]);
        if (nib < 0) {
            return -1;
        }
        if (hi < 0) {
            hi = nib;
            continue;
        }
        if (n >= (uint32_t)VOLUME_DESCRIPTOR_UUID_MAX) {
            return -1;
        }
        out[n++] = (uint8_t)((hi << 4) | nib);
        hi = -1;
    }
    /* A trailing half-byte means the text was cut, and a cut identity is a
     * PREFIX of the intended one -- which would match a different volume rather
     * than none. Refuse it. */
    if (hi >= 0 || n == 0u) {
        return -1;
    }
    return 0;
}

/* PARTITION_SCHEME_* from its rule spelling. Returns 0 on success. */
static int parse_scheme(const char* s, uint32_t* out) {
    if (strcmp(s, "none") == 0) {
        *out = (uint32_t)PARTITION_SCHEME_NONE;
        return 0;
    }
    if (strcmp(s, "mbr") == 0) {
        *out = (uint32_t)PARTITION_SCHEME_MBR;
        return 0;
    }
    if (strcmp(s, "gpt") == 0) {
        *out = (uint32_t)PARTITION_SCHEME_GPT;
        return 0;
    }
    return -1;
}

/* FS_TYPE_* from its rule spelling. `unknown` is a legitimate thing to match on:
 * it means the superblock probe recognised nothing, which is how a rule selects
 * a volume no shipped filesystem claims. */
static int parse_fs_type(const char* s, uint32_t* out) {
    if (strcmp(s, "unknown") == 0) {
        *out = (uint32_t)FS_TYPE_UNKNOWN;
        return 0;
    }
    if (strcmp(s, "fat") == 0) {
        *out = (uint32_t)FS_TYPE_FAT;
        return 0;
    }
    if (strcmp(s, "wfs") == 0) {
        *out = (uint32_t)FS_TYPE_WFS;
        return 0;
    }
    return -1;
}

static int parse_u8_dec(const char* s, uint8_t* out) {
    uint32_t v = 0;
    if (!s || !out || s[0] == '\0') {
        return -1;
    }
    for (uint32_t i = 0; s[i] != '\0'; ++i) {
        if (s[i] < '0' || s[i] > '9') {
            return -1;
        }
        v = v * 10u + (uint32_t)(s[i] - '0');
        if (v > 255u) {
            return -1;
        }
    }
    *out = (uint8_t)v;
    return 0;
}

/* Refuse a rule whose target is not exactly one of the two things a rule can name.
 *
 * `RUN+=` names a MODULE the device manager spawns itself; `ENV{FSTYPE}` names a
 * filesystem TYPE fs-manager mounts, and fs-manager decides which module serves
 * it. Both on one line describe two different actions for one match, and neither
 * describes none -- each is a rule that reads as though it does something.
 *
 * A mount rule additionally requires ENV{MOUNT}: the type says what to mount and
 * the mount says where, and a type with no place is not a mount request that
 * could be sent. Returns non-zero when the line must be refused. */
static int rule_target_invalid(const char* path, const char* fstype, const char* mount) {
    int has_path = (path && path[0] != '\0');
    int has_fstype = (fstype && fstype[0] != '\0');
    if (has_path == has_fstype) {
        return 1;
    }
    if (has_fstype && (!mount || mount[0] == '\0')) {
        return 1;
    }
    return 0;
}

/* A rule token naming ENV{RO}: `ENV{RO}="1"` read-only, `ENV{RO}="0"`
 * writable. Returns 1 when `tok` is not an ENV{RO} token, 0 when it set *out,
 * and -1 for any other spelling or value, which refuses the rule: a mount the
 * author asked to be read-only must not come up writable because the value was
 * misspelled (docs/architecture/18-filesystem-stack.md, "Read-Only Mounts"). */
static int parse_read_only_token(const char* tok, uint8_t* out) {
    static const char key[] = "ENV{RO}";
    const char* p = tok;
    if (strncmp(p, key, sizeof(key) - 1u) != 0) {
        return 1;
    }
    p += sizeof(key) - 1u;
    if (*p != '=') {
        return -1;
    }
    p++;
    while (*p && wasmos_sys_is_space(*p)) {
        p++;
    }
    if (p[0] != '"' || (p[1] != '0' && p[1] != '1') || p[2] != '"') {
        return -1;
    }
    for (const char* q = p + 3; *q; ++q) {
        if (!wasmos_sys_is_space(*q)) {
            return -1;
        }
    }
    *out = (uint8_t)(p[1] == '1');
    return 0;
}

/* Whether `tok` names ENV{RO}, in any spelling. A pci or acpi rule that does
 * is refused: a device rule spawns a driver for a device, not a mount, so the
 * key means nothing there, and a key silently ignored reads as one obeyed. */
static int names_read_only_key(const char* tok) {
    return strncmp(tok, "ENV{RO}", sizeof("ENV{RO}") - 1u) == 0;
}

static int parse_always_spawn_rule_line(const char* line, always_spawn_rule_t* out_rule) {
    char line_buf[256];
    char path[96];
    char* cur = 0;
    char* tok = 0;
    char sub[32];
    char mount[64];
    char fstype[16];
    uint8_t read_only = 0;
    int ro;
    if (!line || !out_rule) {
        return -1;
    }
    if (copy_rule_line(line, line_buf, sizeof(line_buf)) != 0) {
        return -1;
    }
    if (line_buf[0] == '\0') {
        return -1;
    }
    path[0] = '\0';
    sub[0] = '\0';
    mount[0] = '\0';
    fstype[0] = '\0';
    cur = line_buf;
    while ((tok = next_csv_token(&cur)) != 0) {
        tok = (char*)wasmos_sys_trim_left(tok);
        if (extract_op_value(tok, "SUBSYSTEM", "==", sub, sizeof(sub)) == 0) {
            continue;
        }
        if (extract_op_value(tok, "RUN", "+=", path, sizeof(path)) == 0) {
            continue;
        }
        /* Optional beside RUN+=, required beside ENV{FSTYPE}. A boot rule names
         * no device, so nothing about it implies a mount; a filesystem with no
         * backing device can only be placed by being told, and everything else
         * ignores it. */
        if (extract_op_value(tok, "ENV{MOUNT}", "=", mount, sizeof(mount)) == 0) {
            continue;
        }
        if (extract_op_value(tok, "ENV{FSTYPE}", "=", fstype, sizeof(fstype)) == 0) {
            continue;
        }
        ro = parse_read_only_token(tok, &read_only);
        if (ro < 0) {
            return -1;
        }
        if (ro == 0) {
            continue;
        }
    }
    if (strcmp(sub, "boot") != 0) {
        return -1;
    }
    if (rule_target_invalid(path, fstype, mount)) {
        return -1;
    }
    /* ENV{RO}="1" is delivered only in a mount request, where fs-manager
     * refuses a type without a read-only mode: a module spawned by path need
     * not honour `ro=1`, or be a filesystem at all, so RUN+= beside it is
     * refused rather than run writable (docs/architecture/18-filesystem-
     * stack.md, "Read-Only Mounts"). */
    if (read_only && path[0] != '\0') {
        return -1;
    }
    out_rule->active = 1;
    out_rule->queued = 1;
    out_rule->spawned = 0;
    out_rule->given_up = 0;
    str_copy(out_rule->spawn_path, sizeof(out_rule->spawn_path), path);
    str_copy(out_rule->mount, sizeof(out_rule->mount), mount);
    str_copy(out_rule->fstype, sizeof(out_rule->fstype), fstype);
    out_rule->read_only = read_only;
    return 0;
}

void dm_rules_load_always_spawn(device_manager_state_t* state, const char* text) {
    uint32_t out_count = 0;
    if (!state || !text) {
        return;
    }
    for (uint32_t i = 0; i < ALWAYS_SPAWN_RULE_CAP; ++i) {
        state->always_spawn_rules[i].active = 0;
        state->always_spawn_rules[i].queued = 0;
        state->always_spawn_rules[i].spawned = 0;
        state->always_spawn_rules[i].given_up = 0;
    }
    for (int32_t i = 0;;) {
        int32_t line_start = i;
        int32_t line_end = i;
        const char* line = 0;
        while (text[line_end] && text[line_end] != '\n') {
            line_end++;
        }
        line = wasmos_sys_trim_left(&text[line_start]);
        if (line[0] && line[0] != '#' && out_count < ALWAYS_SPAWN_RULE_CAP) {
            if (parse_always_spawn_rule_line(line, &state->always_spawn_rules[out_count]) == 0) {
                out_count++;
            }
        }
        if (text[line_end] == '\0') {
            break;
        }
        i = line_end + 1;
    }
    state->always_spawn_rule_count = out_count;
}

/* Map a rule's DRIVER== value to the backend a publisher reports. The names are
 * the drivers' manifest package names, so a rule spells the backend the same way
 * everything else in the tree names that driver, and no separate taxonomy has to
 * be kept in step. An unrecognised name yields UNKNOWN, which the caller treats
 * as a broken rule rather than a wildcard: a rule naming a backend nobody
 * publishes should be reported, not silently matched against everything. */
static uint8_t block_backend_from_name(const char* name) {
    if (!name) {
        return (uint8_t)BLOCK_BACKEND_UNKNOWN;
    }
    if (strcmp(name, "ata") == 0) {
        return (uint8_t)BLOCK_BACKEND_ATA;
    }
    if (strcmp(name, "virtio-blk") == 0) {
        return (uint8_t)BLOCK_BACKEND_VIRTIO_BLK;
    }
    return (uint8_t)BLOCK_BACKEND_UNKNOWN;
}

static int parse_block_fs_rule_line(const char* line, block_fs_rule_t* out_rule) {
    char line_buf[512];
    char path[96];
    char mount[16];
    char fstype[16];
    uint8_t backend = (uint8_t)BLOCK_BACKEND_UNKNOWN;
    uint8_t unit = 0xFFu;
    char* cur = 0;
    char* tok = 0;
    char sub[32];
    char tmp[64];
    char guid_text[40];
    char label[BLOCK_DESCRIPTOR_LABEL_MAX];
    char name[BLOCK_DESCRIPTOR_ID_MAX];
    char fslabel[VOLUME_DESCRIPTOR_LABEL_MAX];
    char uuid_text[40];
    block_fs_rule_t rule;
    int ro;
    if (!line || !out_rule) {
        return -1;
    }
    memset(&rule, 0, sizeof(rule));
    label[0] = '\0';
    name[0] = '\0';
    fslabel[0] = '\0';
    if (copy_rule_line(line, line_buf, sizeof(line_buf)) != 0) {
        return -1;
    }
    if (line_buf[0] == '\0') {
        return -1;
    }
    path[0] = '\0';
    mount[0] = '\0';
    fstype[0] = '\0';
    sub[0] = '\0';
    cur = line_buf;
    while ((tok = next_csv_token(&cur)) != 0) {
        tok = (char*)wasmos_sys_trim_left(tok);
        if (extract_op_value(tok, "SUBSYSTEM", "==", sub, sizeof(sub)) == 0) {
            continue;
        }
        if (extract_op_value(tok, "RUN", "+=", path, sizeof(path)) == 0) {
            continue;
        }
        if (extract_op_value(tok, "ENV{MOUNT}", "=", mount, sizeof(mount)) == 0) {
            continue;
        }
        if (extract_op_value(tok, "ENV{FSTYPE}", "=", fstype, sizeof(fstype)) == 0) {
            continue;
        }
        ro = parse_read_only_token(tok, &rule.read_only);
        if (ro < 0) {
            return -1;
        }
        if (ro == 0) {
            continue;
        }
        if (extract_op_value(tok, "ATTR{unit}", "==", tmp, sizeof(tmp)) == 0) {
            if (strcmp(tmp, "any") == 0) {
                unit = 0xFFu;
            } else if (parse_u8_dec(tmp, &unit) != 0) {
                return -1;
            }
        }
        if (extract_op_value(tok, "DRIVER", "==", tmp, sizeof(tmp)) == 0) {
            backend = block_backend_from_name(tmp);
            if (backend == BLOCK_BACKEND_UNKNOWN) {
                return -1; /* a named backend nobody publishes matches nothing */
            }
            continue;
        }
        /* Partition matchers. A malformed value is a rejected RULE, not an
         * ignored attribute: a rule that silently dropped the matcher it was
         * written for would match far more than its author asked, and on the
         * mount path that means a filesystem on the wrong volume. */
        if (extract_op_value(tok, "ATTR{type}", "==", guid_text, sizeof(guid_text)) == 0) {
            if (parse_guid(guid_text, rule.type_guid) != 0) {
                return -1;
            }
            rule.has_type_guid = 1;
            continue;
        }
        if (extract_op_value(tok, "ATTR{partuuid}", "==", guid_text, sizeof(guid_text)) == 0) {
            if (parse_guid(guid_text, rule.part_guid) != 0) {
                return -1;
            }
            rule.has_part_guid = 1;
            continue;
        }
        /* An empty value is REFUSED for both, because neither can select
         * anything. A partition's name is not a value the way a filesystem's
         * label is: an MBR partition has no name concept at all and a GPT entry
         * may simply be unnamed, and neither is "a partition named the empty
         * string". A canonical id is never empty either. So an empty matcher here
         * is a rule that can never fire, and this refuses it at load rather than
         * letting it die silently -- the same treatment a partition matcher on a
         * disk rule gets.
         *
         * This is where ATTR{label} differs and must not be copied: a FAT volume
         * may genuinely be NAMED "", the descriptor says so with
         * VOLUME_DESCRIPTOR_FLAG_HAS_LABEL, and ATTR{label}=="" selects exactly
         * those. */
        if (extract_op_value(tok, "ATTR{partlabel}", "==", label, sizeof(label)) == 0) {
            if (label[0] == '\0') {
                return -1;
            }
            continue;
        }
        if (extract_op_value(tok, "ATTR{name}", "==", name, sizeof(name)) == 0) {
            if (name[0] == '\0') {
                return -1;
            }
            continue;
        }
        if (extract_op_value(tok, "ATTR{fstype}", "==", tmp, sizeof(tmp)) == 0) {
            if (parse_fs_type(tmp, &rule.fs_type) != 0) {
                return -1;
            }
            rule.has_fs_type = 1;
            continue;
        }
        if (extract_op_value(tok, "ATTR{scheme}", "==", tmp, sizeof(tmp)) == 0) {
            if (parse_scheme(tmp, &rule.scheme) != 0) {
                return -1;
            }
            rule.has_scheme = 1;
            continue;
        }
        /* Volume matchers. ATTR{label} is the FILESYSTEM's label and is not
         * ATTR{partlabel}: the ESP carries no partition label at all while its
         * FAT boot sector says "QEMU VVFAT". */
        if (extract_op_value(tok, "ATTR{label}", "==", fslabel, sizeof(fslabel)) == 0) {
            rule.has_label = 1;
            continue;
        }
        if (extract_op_value(tok, "ATTR{uuid}", "==", uuid_text, sizeof(uuid_text)) == 0) {
            if (dm_parse_volume_uuid(uuid_text, rule.uuid) != 0) {
                return -1;
            }
            rule.has_uuid = 1;
            continue;
        }
        if (extract_op_value(tok, "ATTR{boot}", "==", tmp, sizeof(tmp)) == 0) {
            if (strcmp(tmp, "1") == 0) {
                rule.boot = 1;
            } else if (strcmp(tmp, "0") == 0) {
                rule.boot = 0;
            } else {
                return -1;
            }
            rule.has_boot = 1;
            continue;
        }
        if (extract_op_value(tok, "ATTR{system}", "==", tmp, sizeof(tmp)) == 0) {
            if (strcmp(tmp, "1") == 0) {
                rule.system = 1;
            } else if (strcmp(tmp, "0") == 0) {
                rule.system = 0;
            } else {
                return -1;
            }
            rule.has_system = 1;
            continue;
        }
    }
    /* Checked BEFORE the "/" default below: a mount rule must SAY where the
     * filesystem goes. Defaulting one to the root would place a volume over the
     * whole namespace because a line forgot a field. */
    if (rule_target_invalid(path, fstype, mount)) {
        return -1;
    }
    /* As on a boot rule (parse_always_spawn_rule_line): ENV{RO}="1" needs
     * ENV{FSTYPE}, because only fs-manager knows which types honour `ro=1`; a
     * module spawned by path -- fs_wfs, which has none -- would mount
     * writable. */
    if (rule.read_only && path[0] != '\0') {
        return -1;
    }
    if (strcmp(sub, "block") == 0) {
        rule.subsystem = (uint8_t)DEVMGR_BLOCK_SUBSYS_DISK;
    } else if (strcmp(sub, "partition") == 0) {
        rule.subsystem = (uint8_t)DEVMGR_BLOCK_SUBSYS_PARTITION;
    } else if (strcmp(sub, "volume") == 0) {
        rule.subsystem = (uint8_t)DEVMGR_BLOCK_SUBSYS_VOLUME;
    } else {
        return -1;
    }
    /* A volume has no partition table of its own to match on, and the block
     * layer's identity fields do not reach it: a volume is a filesystem, not a
     * table entry. Refused for the same reason a partition matcher on a disk
     * rule is -- the author meant a different subsystem, and a dead rule is
     * indistinguishable from a device that never appeared. */
    if (rule.subsystem == (uint8_t)DEVMGR_BLOCK_SUBSYS_VOLUME &&
        (rule.has_type_guid || rule.has_part_guid || rule.has_scheme || label[0])) {
        return -1;
    }
    /* Conversely, the filesystem matchers belong only to a volume. `fstype` on a
     * block or partition rule matched a descriptor field no publisher ever set
     * (see architecture/37 section 9), so it silently matched nothing. */
    if (rule.subsystem != (uint8_t)DEVMGR_BLOCK_SUBSYS_VOLUME &&
        (rule.has_label || rule.has_uuid || rule.has_boot || rule.has_system)) {
        return -1;
    }
    /* A partition matcher on a disk rule is a rule that can never fire: a whole
     * disk carries no label, no PARTUUID and no partition type. Refused rather
     * than tolerated, because the author plainly meant SUBSYSTEM=="partition"
     * and a silently dead rule looks exactly like a device fault. */
    if (rule.subsystem == (uint8_t)DEVMGR_BLOCK_SUBSYS_DISK &&
        (rule.has_type_guid || rule.has_part_guid || label[0] || name[0])) {
        return -1;
    }
    if (!mount[0]) {
        str_copy(mount, sizeof(mount), "/");
    }
    rule.active = 1;
    rule.queued = 0;
    rule.spawned = 0;
    rule.backend = backend;
    rule.unit = unit;
    str_copy(rule.partlabel, sizeof(rule.partlabel), label);
    str_copy(rule.device_name, sizeof(rule.device_name), name);
    str_copy(rule.label, sizeof(rule.label), fslabel);
    str_copy(rule.mount, sizeof(rule.mount), mount);
    str_copy(rule.spawn_path, sizeof(rule.spawn_path), path);
    str_copy(rule.fstype, sizeof(rule.fstype), fstype);
    *out_rule = rule;
    return 0;
}

/* TODO: a refused line vanishes silently. Every loader here runs over the whole
 * rule text and ignores lines belonging to another kind, so "failed to parse" is
 * the normal case and cannot be reported as an error -- but a line REFUSED for
 * being malformed or overlong is a defect the author should see. Distinguishing
 * the two means a return code this module can produce without a console, since
 * it is deliberately pure so the host suite can link it standalone. */
void dm_rules_load_block_fs(device_manager_state_t* state, const char* text) {
    uint32_t out_count = 0;
    if (!state || !text) {
        return;
    }
    /* The armed spawn's index names a row of the table being replaced. An
     * armed block rule whose request is not yet sent is disarmed, so the new
     * table's queue walk re-arms whichever of its rules the device matches; left
     * armed with no row, it would be sent with no mount and retried to its
     * give-up. One whose mount request, submission or watched spawn is in flight
     * stays pending until that answer, which then retires no row
     * (device_manager.c rule_spawn_complete). */
    if (state->rule_spawn_pending && state->active_rule_spawn_kind == RULE_SPAWN_KIND_BLOCK_FS &&
        !state->mount_req_pending && !state->submit_req_pending && !state->watch_spawn_pending) {
        state->rule_spawn_pending = 0;
        state->rule_spawn_retries = 0;
        state->rule_spawn_path[0] = '\0';
        state->active_rule_fstype[0] = '\0';
        state->active_rule_spawn_kind = RULE_SPAWN_KIND_NONE;
        state->active_rule_spawn_generation = 0;
        state->active_rule_spawn_caps = (spawn_caps_t){0};
    }
    state->active_rule_spawn_index = -1;
    for (uint32_t i = 0; i < BLOCK_FS_RULE_CAP; ++i) {
        state->block_fs_rules[i].active = 0;
        state->block_fs_rules[i].queued = 0;
        state->block_fs_rules[i].spawned = 0;
    }
    for (int32_t i = 0;;) {
        int32_t line_start = i;
        int32_t line_end = i;
        const char* line = 0;
        while (text[line_end] && text[line_end] != '\n') {
            line_end++;
        }
        line = wasmos_sys_trim_left(&text[line_start]);
        if (line[0] && line[0] != '#' && out_count < BLOCK_FS_RULE_CAP) {
            if (parse_block_fs_rule_line(line, &state->block_fs_rules[out_count]) == 0) {
                out_count++;
            }
        }
        if (text[line_end] == '\0') {
            break;
        }
        i = line_end + 1;
    }
    state->block_fs_rule_count = out_count;
}

/* ENV{RESTART}: the supervisor's policy names, verbatim (SUPERVISOR_IPC_SUBMIT_REQ).
 * The caller recognises the key before this extracts its value, so a value that
 * does not extract (unquoted, or longer than any policy name) rejects the line
 * instead of leaving the driver unsupervised. Returns 0, or -1. */
static int parse_restart(const char* tok, char* restart, uint32_t cap) {
    if (extract_op_value(tok, "ENV{RESTART}", "=", restart, cap) != 0 ||
        (strcmp(restart, "never") != 0 && strcmp(restart, "on-failure") != 0 &&
         strcmp(restart, "always") != 0)) {
        return -1;
    }
    return 0;
}

static int parse_pci_match_rule_line(const char* line, pci_match_rule_t* out_rule) {
    char line_buf[320];
    char path[96];
    char* cur = 0;
    char* tok = 0;
    char sub[32];
    char tmp[64];
    char restart[12];
    uint8_t class_code = MATCH_ANY_U8;
    uint8_t bus = MATCH_ANY_U8;
    uint8_t slot = MATCH_ANY_U8;
    uint8_t function = MATCH_ANY_U8;
    uint8_t subclass = MATCH_ANY_U8;
    uint8_t prog_if = MATCH_ANY_U8;
    uint16_t vendor_id = MATCH_ANY_U16;
    uint16_t device_id = MATCH_ANY_U16;
    if (!line || !out_rule) {
        return -1;
    }
    if (copy_rule_line(line, line_buf, sizeof(line_buf)) != 0) {
        return -1;
    }
    if (line_buf[0] == '\0') {
        return -1;
    }
    path[0] = '\0';
    sub[0] = '\0';
    restart[0] = '\0';
    cur = line_buf;
    while ((tok = next_csv_token(&cur)) != 0) {
        tok = (char*)wasmos_sys_trim_left(tok);
        if (extract_op_value(tok, "SUBSYSTEM", "==", sub, sizeof(sub)) == 0) {
            continue;
        }
        if (names_read_only_key(tok)) {
            return -1;
        }
        if (extract_op_value(tok, "RUN", "+=", path, sizeof(path)) == 0) {
            continue;
        }
        if (extract_op_value(tok, "ATTR{class}", "==", tmp, sizeof(tmp)) == 0) {
            if (parse_u8_hex(tmp, &class_code) != 0) {
                return -1;
            }
            continue;
        }
        if (extract_op_value(tok, "ATTR{bus}", "==", tmp, sizeof(tmp)) == 0) {
            if (parse_u8_hex(tmp, &bus) != 0) {
                return -1;
            }
            continue;
        }
        if (extract_op_value(tok, "ATTR{slot}", "==", tmp, sizeof(tmp)) == 0) {
            if (parse_u8_hex(tmp, &slot) != 0) {
                return -1;
            }
            continue;
        }
        if (extract_op_value(tok, "ATTR{function}", "==", tmp, sizeof(tmp)) == 0) {
            if (parse_u8_hex(tmp, &function) != 0) {
                return -1;
            }
            continue;
        }
        if (extract_op_value(tok, "ATTR{subclass}", "==", tmp, sizeof(tmp)) == 0) {
            if (parse_u8_hex(tmp, &subclass) != 0) {
                return -1;
            }
            continue;
        }
        if (extract_op_value(tok, "ATTR{prog_if}", "==", tmp, sizeof(tmp)) == 0) {
            if (parse_u8_hex(tmp, &prog_if) != 0) {
                return -1;
            }
            continue;
        }
        if (extract_op_value(tok, "ATTR{vendor}", "==", tmp, sizeof(tmp)) == 0) {
            if (parse_u16_hex(tmp, &vendor_id) != 0) {
                return -1;
            }
            continue;
        }
        if (extract_op_value(tok, "ATTR{device}", "==", tmp, sizeof(tmp)) == 0) {
            if (parse_u16_hex(tmp, &device_id) != 0) {
                return -1;
            }
            continue;
        }
        if (strncmp(tok, "ENV{RESTART}", 12) == 0) {
            if (parse_restart(tok, restart, sizeof(restart)) != 0) {
                return -1;
            }
            continue;
        }
    }
    if (strcmp(sub, "pci") != 0 || path[0] == '\0') {
        return -1;
    }
    out_rule->active = 1;
    out_rule->bus = bus;
    out_rule->slot = slot;
    out_rule->function = function;
    out_rule->class_code = class_code;
    out_rule->subclass = subclass;
    out_rule->prog_if = prog_if;
    out_rule->vendor_id = vendor_id;
    out_rule->device_id = device_id;
    str_copy(out_rule->spawn_path, sizeof(out_rule->spawn_path), path);
    str_copy(out_rule->restart, sizeof(out_rule->restart), restart);
    return 0;
}

uint32_t dm_rules_load_pci_match(device_manager_state_t* state, const char* text) {
    uint32_t out_count = 0;
    uint32_t dropped = 0;
    if (!state || !text) {
        return 0;
    }
    for (uint32_t i = 0; i < PCI_MATCH_RULE_CAP; ++i) {
        state->pci_match_rules[i].active = 0;
        /* The cached module descriptor belongs to the rule that occupied this
         * slot, not to the slot. Loading a rule set rebinds every slot, so the
         * cache must be dropped or the next rule inherits the previous rule's
         * declared windows and capability set. */
        state->pci_match_rules[i].meta_valid = 0;
        state->pci_match_rules[i].meta_from_module = 0;
        state->pci_match_rules[i].meta_pending = 0;
    }
    for (int32_t i = 0;;) {
        int32_t line_start = i;
        int32_t line_end = i;
        const char* line = 0;
        while (text[line_end] && text[line_end] != '\n') {
            line_end++;
        }
        line = wasmos_sys_trim_left(&text[line_start]);
        if (line[0] && line[0] != '#') {
            if (out_count < PCI_MATCH_RULE_CAP) {
                if (parse_pci_match_rule_line(line, &state->pci_match_rules[out_count]) == 0) {
                    out_count++;
                }
            } else {
                static pci_match_rule_t overflow;
                dropped += parse_pci_match_rule_line(line, &overflow) == 0 ? 1u : 0u;
            }
        }
        if (text[line_end] == '\0') {
            break;
        }
        i = line_end + 1;
    }
    state->pci_match_rule_count = out_count;
    return dropped;
}

static int parse_acpi_match_rule_line(const char* line, acpi_match_rule_t* out_rule) {
    char line_buf[256];
    char path[96];
    char* cur = 0;
    char* tok = 0;
    char sub[32];
    char tmp[64];
    char restart[12];
    uint8_t class_code = MATCH_ANY_U8;
    uint8_t subclass = MATCH_ANY_U8;
    uint16_t io_base = 0;
    uint8_t console = MATCH_ANY_U8;
    char hid[WASMOS_ACPI_HID_MAX];
    if (!line || !out_rule) {
        return -1;
    }
    if (copy_rule_line(line, line_buf, sizeof(line_buf)) != 0) {
        return -1;
    }
    if (line_buf[0] == '\0') {
        return -1;
    }
    path[0] = '\0';
    sub[0] = '\0';
    restart[0] = '\0';
    hid[0] = '\0';
    cur = line_buf;
    while ((tok = next_csv_token(&cur)) != 0) {
        tok = (char*)wasmos_sys_trim_left(tok);
        if (extract_op_value(tok, "SUBSYSTEM", "==", sub, sizeof(sub)) == 0) {
            continue;
        }
        if (names_read_only_key(tok)) {
            return -1;
        }
        if (extract_op_value(tok, "RUN", "+=", path, sizeof(path)) == 0) {
            continue;
        }
        if (extract_op_value(tok, "ATTR{class}", "==", tmp, sizeof(tmp)) == 0) {
            if (parse_u8_hex(tmp, &class_code) != 0) {
                return -1;
            }
            continue;
        }
        if (extract_op_value(tok, "ATTR{subclass}", "==", tmp, sizeof(tmp)) == 0) {
            if (parse_u8_hex(tmp, &subclass) != 0) {
                return -1;
            }
            continue;
        }
        if (extract_op_value(tok, "ATTR{io}", "==", tmp, sizeof(tmp)) == 0) {
            if (parse_u16_hex(tmp, &io_base) != 0 || io_base == 0) {
                return -1;
            }
            continue;
        }
        /* A _HID that does not fit its 8 characters names no device. The line
         * is rejected: skipping the token would leave a rule that matches every
         * ACPI device. */
        if (strncmp(tok, "ATTR{hid}", 9) == 0) {
            if (extract_op_value(tok, "ATTR{hid}", "==", tmp, sizeof(tmp)) != 0 || tmp[0] == '\0' ||
                strlen(tmp) >= sizeof(hid)) {
                return -1;
            }
            str_copy(hid, sizeof(hid), tmp);
            continue;
        }
        /* "1" is the device the firmware names as console, "0" any other. */
        if (strncmp(tok, "ATTR{console}", 13) == 0) {
            if (extract_op_value(tok, "ATTR{console}", "==", tmp, sizeof(tmp)) != 0 ||
                (strcmp(tmp, "0") != 0 && strcmp(tmp, "1") != 0)) {
                return -1;
            }
            console = tmp[0] == '1' ? 1u : 0u;
            continue;
        }
        if (strncmp(tok, "ENV{RESTART}", 12) == 0) {
            if (parse_restart(tok, restart, sizeof(restart)) != 0) {
                return -1;
            }
            continue;
        }
    }
    if (strcmp(sub, "acpi") != 0 || path[0] == '\0') {
        return -1;
    }
    out_rule->active = 1;
    out_rule->class_code = class_code;
    out_rule->subclass = subclass;
    out_rule->io_base = io_base;
    str_copy(out_rule->hid, sizeof(out_rule->hid), hid);
    out_rule->console = console;
    str_copy(out_rule->spawn_path, sizeof(out_rule->spawn_path), path);
    str_copy(out_rule->restart, sizeof(out_rule->restart), restart);
    return 0;
}

uint32_t dm_rules_load_acpi_match(device_manager_state_t* state, const char* text) {
    uint32_t out_count = 0;
    uint32_t dropped = 0;
    if (!state || !text) {
        return 0;
    }
    for (uint32_t i = 0; i < ACPI_MATCH_RULE_CAP; ++i) {
        state->acpi_match_rules[i].active = 0;
        state->acpi_match_rules[i].subclass = MATCH_ANY_U8;
        state->acpi_match_rules[i].console = MATCH_ANY_U8;
        state->acpi_match_rules[i].io_base = 0;
    }
    for (int32_t i = 0;;) {
        int32_t line_start = i;
        int32_t line_end = i;
        const char* line = 0;
        while (text[line_end] && text[line_end] != '\n') {
            line_end++;
        }
        line = wasmos_sys_trim_left(&text[line_start]);
        if (line[0] && line[0] != '#') {
            if (out_count < ACPI_MATCH_RULE_CAP) {
                if (parse_acpi_match_rule_line(line, &state->acpi_match_rules[out_count]) == 0) {
                    out_count++;
                }
            } else {
                static acpi_match_rule_t overflow;
                dropped += parse_acpi_match_rule_line(line, &overflow) == 0 ? 1u : 0u;
            }
        }
        if (text[line_end] == '\0') {
            break;
        }
        i = line_end + 1;
    }
    state->acpi_match_rule_count = out_count;
    return dropped;
}

int dm_acpi_rule_matches(const acpi_match_rule_t* rule, const pci_device_record_t* rec) {
    if (!rule || !rec || rec->bus != 0xFFu) {
        return 0;
    }
    if (rule->class_code != MATCH_ANY_U8 && rec->class_code != rule->class_code) {
        return 0;
    }
    if (rule->subclass != MATCH_ANY_U8 && rec->subclass != rule->subclass) {
        return 0;
    }
    if (rule->io_base != 0 && rec->io_port_base != rule->io_base) {
        return 0;
    }
    if (rule->hid[0] != '\0' && strcmp(rec->hid, rule->hid) != 0) {
        return 0;
    }
    if (rule->console != MATCH_ANY_U8 &&
        ((rec->acpi_flags & WASMOS_ACPI_DEVICE_CONSOLE) != 0u ? 1u : 0u) != rule->console) {
        return 0;
    }
    return 1;
}

uint32_t dm_rules_text_usable(char* text, int32_t read_len, uint32_t cap, int* truncated) {
    uint32_t len = read_len < 0 ? 0u : (uint32_t)read_len;
    *truncated = 0;
    if (len > cap) {
        *truncated = 1;
        len = cap;
        while (len > 0u && text[len - 1u] != '\n') {
            len--;
        }
    }
    text[len] = '\0';
    return len;
}
