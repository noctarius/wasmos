/* wap_meta.c - .wap header, asset table and app-manifest CBOR reading.
 * Contract: wasmos/wap_meta.h. */
#include "wasmos/wap_meta.h"

#include <string.h>

#include "cbor.h"
#include "wasmos_cap_names.h"

/* TinyCBOR validates before subset_walk sees the input, recursing once per
 * nested container up to CBOR_PARSER_MAX_RECURSIONS (1024 by default). The build
 * bounds that to the subset's depth -- WASMOS_CBOR_MAX_DEPTH containers, plus the
 * top level TinyCBOR counts -- so a deeply nested manifest is refused before it
 * can exhaust a guest's stack. */
#if !defined(CBOR_PARSER_MAX_RECURSIONS) || CBOR_PARSER_MAX_RECURSIONS != 9
#error                                                                                             \
    "build TinyCBOR for wap_meta.c with -DCBOR_PARSER_MAX_RECURSIONS=9 (BUILD.py's tinycbor flags)"
#endif
_Static_assert(WASMOS_CBOR_MAX_DEPTH + 1u == 9u,
               "CBOR_PARSER_MAX_RECURSIONS tracks WASMOS_CBOR_MAX_DEPTH");

/* ---- header and assets ------------------------------------------------------------ */

/* The header length of the package whose first `len` bytes are `head`: the
 * length its version is bound to (wasmos_app_header_size), or 0 when `len`
 * does not reach the version field or the version is not one this reader
 * accepts. */
static uint32_t wap_header_len(const uint8_t* head, uint32_t len) {
    uint16_t version = 0;
    if (!head || len < WASMOS_APP_MAGIC_LEN + sizeof(version)) {
        return 0u;
    }
    memcpy(&version, head + WASMOS_APP_MAGIC_LEN, sizeof(version));
    return wasmos_app_header_size(version);
}

/* Copies the header in the first `len` bytes of `head` into *hdr, the fields
 * past an older version's header zeroed. Returns 0, or -1 when `len` is
 * shorter than the header its version names (or no version is readable). */
static int wap_copy_header(const uint8_t* head, uint32_t len, wasmos_app_header_t* hdr) {
    const uint32_t header_len = wap_header_len(head, len);
    if (header_len == 0u || len < header_len) {
        return -1;
    }
    memset(hdr, 0, sizeof(*hdr));
    memcpy(hdr, head, header_len);
    return 0;
}

int32_t wasmos_wap_cap_mask(const uint8_t* head, uint32_t len, uint32_t* out_mask,
                            uint32_t* needed) {
    wasmos_wap_info_t info;
    wasmos_app_header_t hdr;
    if (!out_mask) {
        return WASMOS_ERR_PACKAGE_BAD_HEADER;
    }
    /* A header of the version's own length, or the longest one when the
     * version is not there yet or is unknown (which the read refuses). */
    const uint32_t header_len = wap_header_len(head, len);
    if (head && len < (header_len != 0u ? header_len : (uint32_t)sizeof(hdr))) {
        if (needed) {
            *needed = header_len != 0u ? header_len : (uint32_t)sizeof(hdr);
        }
        return WASMOS_ERR_PACKAGE_SHORT;
    }
    const int32_t rc = wasmos_wap_read_header(head, len, &info);
    if (rc != WASMOS_ERR_NONE) {
        return rc;
    }
    (void)wap_copy_header(head, len, &hdr);
    if (hdr.dep_count > WASMOS_APP_MAX_DEPS || hdr.name_len > WASMOS_APP_MAX_HEAD_NAME ||
        hdr.entry_len > WASMOS_APP_MAX_HEAD_NAME) {
        return WASMOS_ERR_PACKAGE_BAD_CAPS;
    }
    /* Walk to the records' end, asking for more bytes whenever the next fixed
     * part or name is not there yet. The name, entry and dependency records
     * are bounded above, so the offset cannot wrap before the capability
     * records; those are as many as cap_count says, so their walk compares
     * against the bytes left (len - at, with at <= len) instead of adding to
     * the offset. */
    uint32_t at = hdr.header_size + hdr.name_len + hdr.entry_len;
    uint32_t mask = 0u;
    for (uint32_t i = 0; i < hdr.dep_count; ++i) {
        wasmos_app_dep_record_t dep;
        if (len < at + sizeof(dep)) {
            goto short_read;
        }
        memcpy(&dep, head + at, sizeof(dep));
        at += sizeof(dep) + dep.name_len;
    }
    for (uint32_t i = 0; i < hdr.cap_count; ++i) {
        wasmos_cap_request_t cap;
        if (at > len || len - at < sizeof(cap)) {
            goto short_read;
        }
        memcpy(&cap, head + at, sizeof(cap));
        if (cap.name_len == 0u || cap.name_len > WASMOS_APP_MAX_HEAD_NAME) {
            return WASMOS_ERR_PACKAGE_BAD_CAPS;
        }
        at += sizeof(cap);
        if (len - at < cap.name_len) {
            at += cap.name_len;
            goto short_read;
        }
        const char* name = (const char*)(head + at);
        at += cap.name_len;
        static const char basic[] = "ipc.basic";
        if (cap.name_len == sizeof(basic) - 1u && memcmp(name, basic, cap.name_len) == 0) {
            continue;
        }
        const int32_t kind = wasmos_cap_kind_from_name(name, cap.name_len);
        if (kind < 0) {
            return WASMOS_ERR_PACKAGE_BAD_CAPS;
        }
        mask |= 1u << (uint32_t)kind;
    }
    *out_mask = mask;
    return WASMOS_ERR_NONE;
short_read:
    /* Past the record cut short, and room for the ones after it. */
    if (needed) {
        *needed = at <= UINT32_MAX - WASMOS_APP_CAPS_READ_SLACK ? at + WASMOS_APP_CAPS_READ_SLACK
                                                                : UINT32_MAX;
    }
    return WASMOS_ERR_PACKAGE_SHORT;
}

int32_t wasmos_wap_read_header(const uint8_t* head, uint32_t len, wasmos_wap_info_t* out) {
    wasmos_app_header_t hdr;
    if (!head || !out || wap_copy_header(head, len, &hdr) != 0) {
        return WASMOS_ERR_PACKAGE_BAD_HEADER;
    }
    if (memcmp(hdr.magic, WASMOS_APP_MAGIC, WASMOS_APP_MAGIC_LEN) != 0 ||
        hdr.version < WASMOS_APP_VERSION_MIN || hdr.version > WASMOS_APP_VERSION ||
        hdr.header_size != wasmos_app_header_size(hdr.version) ||
        hdr.asset_count > WASMOS_APP_MAX_ASSETS || hdr.asset_size > WASMOS_APP_MAX_ASSET_BYTES ||
        (hdr.asset_count == 0u) != (hdr.asset_size == 0u) ||
        (hdr.asset_count == 0u && hdr.asset_offset != 0u) ||
        (hdr.asset_count != 0u && hdr.asset_offset < hdr.header_size) ||
        hdr.asset_size > UINT32_MAX - hdr.asset_offset) {
        return WASMOS_ERR_PACKAGE_BAD_HEADER;
    }
    out->flags = hdr.flags;
    out->asset_count = hdr.asset_count;
    out->asset_offset = hdr.asset_offset;
    out->asset_size = hdr.asset_size;
    return WASMOS_ERR_NONE;
}

static int asset_name_valid(const uint8_t* name, uint32_t len) {
    if (len == 0u || len > WASMOS_APP_ASSET_NAME_MAX || name[0] == '.') {
        return 0;
    }
    for (uint32_t i = 0; i < len; ++i) {
        uint8_t c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '.' || c == '_' || c == '-')) {
            return 0;
        }
    }
    return 1;
}

/* Decodes the record at *off into *out and advances *off past its data. */
static int32_t asset_next(const uint8_t* table, uint32_t size, uint32_t* off,
                          wasmos_wap_asset_t* out) {
    wasmos_app_asset_record_t rec;
    uint32_t o = *off;
    if (size - o < sizeof(rec)) {
        return WASMOS_ERR_PACKAGE_BAD_ASSETS;
    }
    memcpy(&rec, table + o, sizeof(rec));
    o += (uint32_t)sizeof(rec);
    if (rec.format == 0u || size - o < rec.name_len || !asset_name_valid(table + o, rec.name_len)) {
        return WASMOS_ERR_PACKAGE_BAD_ASSETS;
    }
    out->format = rec.format;
    out->name = (const char*)(table + o);
    out->name_len = rec.name_len;
    o += rec.name_len;
    if (size - o < rec.size) {
        return WASMOS_ERR_PACKAGE_BAD_ASSETS;
    }
    out->data = table + o;
    out->size = rec.size;
    *off = o + rec.size;
    return WASMOS_ERR_NONE;
}

int32_t wasmos_wap_asset_at(const uint8_t* table, uint32_t size, uint32_t count, uint32_t index,
                            wasmos_wap_asset_t* out) {
    if (!table || !out || count > WASMOS_APP_MAX_ASSETS) {
        return WASMOS_ERR_PACKAGE_BAD_ASSETS;
    }
    if (index >= count) {
        return WASMOS_ERR_PACKAGE_NO_ASSET;
    }
    uint32_t off = 0;
    for (uint32_t i = 0; i <= index; ++i) {
        int32_t rc = asset_next(table, size, &off, out);
        if (rc != WASMOS_ERR_NONE) {
            return rc;
        }
    }
    return WASMOS_ERR_NONE;
}

int32_t wasmos_wap_asset_find(const uint8_t* table, uint32_t size, uint32_t count, const char* name,
                              wasmos_wap_asset_t* out) {
    if (!table || !name || !out || count > WASMOS_APP_MAX_ASSETS) {
        return WASMOS_ERR_PACKAGE_BAD_ASSETS;
    }
    uint32_t want = (uint32_t)strlen(name);
    uint32_t off = 0;
    int found = 0;
    for (uint32_t i = 0; i < count; ++i) {
        wasmos_wap_asset_t a;
        int32_t rc = asset_next(table, size, &off, &a);
        if (rc != WASMOS_ERR_NONE) {
            return rc;
        }
        /* A name repeated anywhere in the table makes the table invalid. */
        uint32_t prev_off = 0;
        for (uint32_t j = 0; j < i; ++j) {
            wasmos_wap_asset_t p;
            if (asset_next(table, size, &prev_off, &p) != WASMOS_ERR_NONE) {
                return WASMOS_ERR_PACKAGE_BAD_ASSETS;
            }
            if (p.name_len == a.name_len && memcmp(p.name, a.name, a.name_len) == 0) {
                return WASMOS_ERR_PACKAGE_BAD_ASSETS;
            }
        }
        if (!found && a.name_len == want && memcmp(a.name, name, want) == 0) {
            *out = a;
            found = 1;
        }
    }
    if (off != size) {
        return WASMOS_ERR_PACKAGE_BAD_ASSETS;
    }
    return found ? WASMOS_ERR_NONE : WASMOS_ERR_PACKAGE_NO_ASSET;
}

int32_t wasmos_wap_manifest(const uint8_t* table, uint32_t size, uint32_t count,
                            wasmos_cbor_item_t* root) {
    wasmos_wap_asset_t a;
    int32_t rc = wasmos_wap_asset_find(table, size, count, WASMOS_APP_MANIFEST_ASSET, &a);
    if (rc != WASMOS_ERR_NONE) {
        return rc;
    }
    if (a.format != WASMOS_APP_ASSET_FORMAT_CBOR) {
        return WASMOS_ERR_PACKAGE_MANIFEST_NOT_CBOR;
    }
    if (a.size > WASMOS_APP_MANIFEST_MAX) {
        return WASMOS_ERR_PACKAGE_MANIFEST_TOO_LARGE;
    }
    return wasmos_cbor_validate(a.data, a.size, root);
}

/* ---- CBOR ----------------------------------------------------------------------------
 * TinyCBOR (libs/tinycbor) parses and validates; this layer applies the subset:
 * TinyCBOR's validator enforces the deterministic form, text map keys, UTF-8,
 * no tags and no indefinite lengths, and subset_walk refuses the item types the
 * validator lets through (floats, byte strings, null, simple values) and bounds
 * the nesting. */

static const uint32_t k_validate_flags =
    CborValidateCanonicalFormat | CborValidateMapKeysAreUnique | CborValidateMapKeysAreString |
    CborValidateUtf8 | CborValidateNoTags | CborValidateNoUndefined | CborValidateCompleteData;

/* The package code for a TinyCBOR error. */
static int32_t cbor_status(CborError err) {
    switch (err) {
    case CborNoError:
        return WASMOS_ERR_NONE;
    case CborErrorOverlongEncoding:
    case CborErrorMapNotSorted:
    case CborErrorMapKeysNotUnique:
    case CborErrorDuplicateObjectKeys:
        return WASMOS_ERR_PACKAGE_CBOR_NOT_DETERMINISTIC;
    case CborErrorUnknownLength:
    case CborErrorExcludedType:
    case CborErrorExcludedValue:
    case CborErrorMapKeyNotString:
    case CborErrorUnknownTag:
    case CborErrorInappropriateTagForType:
    case CborErrorUnknownSimpleType:
    case CborErrorUnsupportedType:
        return WASMOS_ERR_PACKAGE_CBOR_UNSUPPORTED;
    case CborErrorNestingTooDeep:
        return WASMOS_ERR_PACKAGE_CBOR_TOO_DEEP;
    default:
        return WASMOS_ERR_PACKAGE_CBOR_MALFORMED;
    }
}

/* Refuses, below and at `it`, every item type outside the subset and nesting
 * deeper than WASMOS_CBOR_MAX_DEPTH; advances `it` past the item. */
static int32_t subset_walk(CborValue* it, uint32_t depth) {
    CborType type = cbor_value_get_type(it);
    if (type == CborArrayType || type == CborMapType) {
        if (depth >= WASMOS_CBOR_MAX_DEPTH) {
            return WASMOS_ERR_PACKAGE_CBOR_TOO_DEEP;
        }
        CborValue inner;
        CborError err = cbor_value_enter_container(it, &inner);
        while (!err && !cbor_value_at_end(&inner)) {
            int32_t rc = subset_walk(&inner, depth + 1u);
            if (rc != WASMOS_ERR_NONE) {
                return rc;
            }
        }
        err = err ? err : cbor_value_leave_container(it, &inner);
        return cbor_status(err);
    }
    if (type != CborIntegerType && type != CborTextStringType && type != CborBooleanType) {
        return WASMOS_ERR_PACKAGE_CBOR_UNSUPPORTED;
    }
    return cbor_status(cbor_value_advance(it));
}

int32_t wasmos_cbor_validate(const uint8_t* buf, uint32_t len, wasmos_cbor_item_t* root) {
    CborParser parser;
    CborValue it;
    if (!buf || !root || len == 0u) {
        return WASMOS_ERR_PACKAGE_CBOR_MALFORMED;
    }
    int32_t rc = cbor_status(cbor_parser_init(buf, len, 0, &parser, &it));
    if (rc == WASMOS_ERR_NONE) {
        rc = cbor_status(cbor_value_validate(&it, k_validate_flags));
    }
    if (rc == WASMOS_ERR_NONE) {
        rc = subset_walk(&it, 0u);
    }
    if (rc != WASMOS_ERR_NONE) {
        return rc;
    }
    root->p = buf;
    root->len = len;
    return WASMOS_ERR_NONE;
}

/* A parser over exactly `item`'s bytes. */
static int32_t item_open(const wasmos_cbor_item_t* item, CborParser* parser, CborValue* it) {
    if (!item || !item->p || item->len == 0u) {
        return WASMOS_ERR_PACKAGE_CBOR_TYPE;
    }
    return cbor_status(cbor_parser_init(item->p, item->len, 0, parser, it));
}

/* Records the item at `v` as *out and advances `v` past it. */
static int32_t item_take(CborValue* v, wasmos_cbor_item_t* out) {
    const uint8_t* start = cbor_value_get_next_byte(v);
    int32_t rc = cbor_status(cbor_value_advance(v));
    if (rc != WASMOS_ERR_NONE) {
        return rc;
    }
    out->p = start;
    out->len = (uint32_t)(cbor_value_get_next_byte(v) - start);
    return WASMOS_ERR_NONE;
}

int32_t wasmos_cbor_map_get(const wasmos_cbor_item_t* map, const char* key,
                            wasmos_cbor_item_t* out) {
    CborParser parser;
    CborValue it;
    CborValue v;
    int32_t rc = item_open(map, &parser, &it);
    if (rc != WASMOS_ERR_NONE) {
        return rc;
    }
    if (!cbor_value_is_map(&it)) {
        return WASMOS_ERR_PACKAGE_CBOR_TYPE;
    }
    rc = cbor_status(cbor_value_map_find_value(&it, key, &v));
    if (rc != WASMOS_ERR_NONE) {
        return rc;
    }
    if (!cbor_value_is_valid(&v)) {
        return WASMOS_ERR_PACKAGE_CBOR_NO_KEY;
    }
    return item_take(&v, out);
}

int32_t wasmos_cbor_text(const wasmos_cbor_item_t* item, const char** s, uint32_t* len) {
    CborParser parser;
    CborValue it;
    const char* chunk;
    size_t n;
    int32_t rc = item_open(item, &parser, &it);
    if (rc != WASMOS_ERR_NONE) {
        return rc;
    }
    if (!cbor_value_is_text_string(&it) || !cbor_value_is_length_known(&it)) {
        return WASMOS_ERR_PACKAGE_CBOR_TYPE;
    }
    /* A definite-length string is one chunk; TinyCBOR hands chunks out only
     * inside a string iteration. */
    rc = cbor_status(cbor_value_begin_string_iteration(&it));
    if (rc == WASMOS_ERR_NONE) {
        rc = cbor_status(cbor_value_get_text_string_chunk(&it, &chunk, &n, &it));
    }
    if (rc != WASMOS_ERR_NONE) {
        return rc;
    }
    /* An empty string has no chunk: TinyCBOR reports it as a NULL pointer. */
    *s = chunk ? chunk : (const char*)item->p + item->len;
    *len = chunk ? (uint32_t)n : 0u;
    return WASMOS_ERR_NONE;
}

int32_t wasmos_cbor_uint(const wasmos_cbor_item_t* item, uint64_t* value) {
    CborParser parser;
    CborValue it;
    int32_t rc = item_open(item, &parser, &it);
    if (rc != WASMOS_ERR_NONE) {
        return rc;
    }
    if (!cbor_value_is_unsigned_integer(&it)) {
        return WASMOS_ERR_PACKAGE_CBOR_TYPE;
    }
    return cbor_status(cbor_value_get_uint64(&it, value));
}

int32_t wasmos_cbor_bool(const wasmos_cbor_item_t* item, int* value) {
    CborParser parser;
    CborValue it;
    bool b = false;
    int32_t rc = item_open(item, &parser, &it);
    if (rc != WASMOS_ERR_NONE) {
        return rc;
    }
    if (!cbor_value_is_boolean(&it)) {
        return WASMOS_ERR_PACKAGE_CBOR_TYPE;
    }
    rc = cbor_status(cbor_value_get_boolean(&it, &b));
    *value = b ? 1 : 0;
    return rc;
}

int32_t wasmos_cbor_array_len(const wasmos_cbor_item_t* array, uint32_t* count) {
    CborParser parser;
    CborValue it;
    size_t n = 0;
    int32_t rc = item_open(array, &parser, &it);
    if (rc != WASMOS_ERR_NONE) {
        return rc;
    }
    if (!cbor_value_is_array(&it)) {
        return WASMOS_ERR_PACKAGE_CBOR_TYPE;
    }
    rc = cbor_status(cbor_value_get_array_length(&it, &n));
    if (rc == WASMOS_ERR_NONE && n > UINT32_MAX) {
        rc = WASMOS_ERR_PACKAGE_CBOR_MALFORMED;
    }
    *count = (uint32_t)n;
    return rc;
}

int32_t wasmos_cbor_array_at(const wasmos_cbor_item_t* array, uint32_t index,
                             wasmos_cbor_item_t* out) {
    CborParser parser;
    CborValue it;
    CborValue el;
    int32_t rc = item_open(array, &parser, &it);
    if (rc != WASMOS_ERR_NONE) {
        return rc;
    }
    if (!cbor_value_is_array(&it)) {
        return WASMOS_ERR_PACKAGE_CBOR_TYPE;
    }
    rc = cbor_status(cbor_value_enter_container(&it, &el));
    for (uint32_t i = 0; rc == WASMOS_ERR_NONE; ++i) {
        if (cbor_value_at_end(&el)) {
            return WASMOS_ERR_PACKAGE_CBOR_NO_KEY;
        }
        if (i == index) {
            return item_take(&el, out);
        }
        rc = cbor_status(cbor_value_advance(&el));
    }
    return rc;
}
