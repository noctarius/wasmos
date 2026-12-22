/* libcbor.c - the reader and writer of wasmos/libcbor.h over TinyCBOR
 * (libs/tinycbor, v7.1), which the build compiles without floating point and
 * with CBOR_PARSER_MAX_RECURSIONS = WASMOS_CBOR_MAX_DEPTH + 1. */

#include "wasmos/libcbor.h"

#include <stdlib.h>
#include <string.h>

#include "cbor.h"
#include "wasmos/api.h"

#if !defined(CBOR_PARSER_MAX_RECURSIONS) || CBOR_PARSER_MAX_RECURSIONS != 9
#error "TinyCBOR must be built with CBOR_PARSER_MAX_RECURSIONS=9 (WASMOS_CBOR_MAX_DEPTH + 1)"
#endif

/* stack[0] iterates the top level; stack[depth] holds the current item, inside
 * the arrays and maps stack[0 .. depth - 1] are positioned at. */
struct wasmos_cbor_reader {
    CborParser parser;
    CborValue stack[WASMOS_CBOR_MAX_DEPTH + 1u];
    uint32_t depth;
};

/* stack[depth] is the array or map items are appended to, stack[0] the top
 * level; `error` is the code that spent the writer, 0 while it is usable. */
/* What the writer knows of one open level, the top level being stack[0]. */
typedef struct {
    uint32_t values; /* whole values written into it; a tagged value is one */
    uint32_t tags;   /* tags written since its last value, still to be followed */
    uint32_t cost;   /* levels its container takes: 1 plus the tags before it */
    int map;         /* its values alternate key, value */
} writer_level_t;

struct wasmos_cbor_writer {
    uint8_t* buf;
    uint32_t len;
    uint32_t cap;
    CborEncoder stack[WASMOS_CBOR_MAX_DEPTH + 1u];
    writer_level_t level[WASMOS_CBOR_MAX_DEPTH + 1u];
    uint32_t depth; /* open arrays and maps */
    /* Open arrays and maps plus the tags around them and the tags pending at
     * the current level: TinyCBOR's validation takes one level for each
     * (cbor_value_validate), so this is the nesting the reader sees. */
    uint32_t nest;
    int32_t error;
};

/* The packed code for a TinyCBOR error. */
static int32_t cbor_code(CborError err) {
    switch (err) {
    case CborNoError:
        return WASMOS_ERR_NONE;
    case CborErrorOutOfMemory:
        return WASMOS_NOMEM;
    case CborErrorNestingTooDeep:
        return WASMOS_ERR_CBOR_TOO_DEEP;
    case CborErrorIllegalType:
        return WASMOS_ERR_CBOR_TYPE;
    case CborErrorDataTooLarge:
        return WASMOS_ERR_CBOR_RANGE;
    case CborErrorUnknownLength:
        return WASMOS_ERR_CBOR_UNKNOWN_LENGTH;
    case CborErrorTooManyItems:
    case CborErrorTooFewItems:
        return WASMOS_ERR_CBOR_COUNT;
    case CborErrorUnsupportedType:
        return WASMOS_ERR_CBOR_UNSUPPORTED;
    default:
        return WASMOS_ERR_CBOR_MALFORMED;
    }
}

/* ---- reader ------------------------------------------------------------------ */

static const CborValue* reader_at(const wasmos_cbor_reader_t* r) {
    return &r->stack[r->depth];
}

int32_t wasmos_cbor_reader_new(const uint8_t* buf, uint32_t len, wasmos_cbor_reader_t** out) {
    if (!buf || !out) {
        return WASMOS_INVAL;
    }
    *out = NULL;
    if (len == 0u) {
        return WASMOS_ERR_CBOR_MALFORMED;
    }
    wasmos_cbor_reader_t* r = (wasmos_cbor_reader_t*)calloc(1u, sizeof(*r));
    if (!r) {
        return WASMOS_NOMEM;
    }
    CborError err = cbor_parser_init(buf, len, 0, &r->parser, &r->stack[0]);
    if (err == CborNoError) {
        /* Validates every container to its end, and that one item fills the
         * buffer, so the accessors never meet malformed input. */
        err = cbor_value_validate(&r->stack[0], CborValidateBasic | CborValidateCompleteData);
    }
    if (err != CborNoError) {
        free(r);
        return err == CborErrorOutOfMemory ? WASMOS_ERR_CBOR_MALFORMED : cbor_code(err);
    }
    *out = r;
    return WASMOS_ERR_NONE;
}

void wasmos_cbor_reader_free(wasmos_cbor_reader_t* reader) {
    free(reader);
}

int32_t wasmos_cbor_reader_type(const wasmos_cbor_reader_t* reader) {
    if (!reader || cbor_value_at_end(reader_at(reader))) {
        return WASMOS_CBOR_END;
    }
    switch (cbor_value_get_type(reader_at(reader))) {
    case CborIntegerType:
        return cbor_value_is_unsigned_integer(reader_at(reader)) ? WASMOS_CBOR_UINT
                                                                 : WASMOS_CBOR_NEGINT;
    case CborByteStringType:
        return WASMOS_CBOR_BYTES;
    case CborTextStringType:
        return WASMOS_CBOR_TEXT;
    case CborArrayType:
        return WASMOS_CBOR_ARRAY;
    case CborMapType:
        return WASMOS_CBOR_MAP;
    case CborTagType:
        return WASMOS_CBOR_TAG;
    case CborBooleanType:
        return WASMOS_CBOR_BOOL;
    case CborNullType:
        return WASMOS_CBOR_NULL;
    case CborUndefinedType:
        return WASMOS_CBOR_UNDEFINED;
    case CborHalfFloatType:
    case CborFloatType:
    case CborDoubleType:
        return WASMOS_CBOR_FLOAT;
    case CborSimpleType:
        return WASMOS_CBOR_SIMPLE;
    default:
        return WASMOS_CBOR_END;
    }
}

int32_t wasmos_cbor_reader_next(wasmos_cbor_reader_t* reader) {
    if (!reader) {
        return WASMOS_INVAL;
    }
    CborValue* it = &reader->stack[reader->depth];
    if (cbor_value_at_end(it)) {
        return WASMOS_ERR_CBOR_END;
    }
    return cbor_code(cbor_value_advance(it));
}

int32_t wasmos_cbor_reader_enter(wasmos_cbor_reader_t* reader) {
    if (!reader) {
        return WASMOS_INVAL;
    }
    const CborValue* it = reader_at(reader);
    if (cbor_value_at_end(it) || !cbor_value_is_container(it)) {
        return WASMOS_ERR_CBOR_TYPE;
    }
    /* The buffer was validated against the same depth. */
    if (reader->depth >= WASMOS_CBOR_MAX_DEPTH) {
        return WASMOS_ERR_CBOR_TOO_DEEP;
    }
    CborError err = cbor_value_enter_container(it, &reader->stack[reader->depth + 1u]);
    if (err == CborNoError) {
        reader->depth++;
    }
    return cbor_code(err);
}

int32_t wasmos_cbor_reader_leave(wasmos_cbor_reader_t* reader) {
    if (!reader) {
        return WASMOS_INVAL;
    }
    if (reader->depth == 0u) {
        return WASMOS_ERR_CBOR_NOT_IN_CONTAINER;
    }
    CborValue* inner = &reader->stack[reader->depth];
    CborError err = CborNoError;
    while (err == CborNoError && !cbor_value_at_end(inner)) {
        err = cbor_value_advance(inner);
    }
    if (err == CborNoError) {
        err = cbor_value_leave_container(&reader->stack[reader->depth - 1u], inner);
    }
    if (err == CborNoError) {
        reader->depth--;
    }
    return cbor_code(err);
}

int32_t wasmos_cbor_reader_find(wasmos_cbor_reader_t* reader, const char* key, uint32_t len) {
    if (!reader || (!key && len != 0u)) {
        return WASMOS_INVAL;
    }
    if (reader->depth == 0u) {
        return WASMOS_ERR_CBOR_NOT_IN_CONTAINER;
    }
    /* While the reader is inside a container, the iterator a level up stays
     * at that container (cbor_value_enter_container). */
    const CborValue* map = &reader->stack[reader->depth - 1u];
    if (!cbor_value_is_map(map)) {
        return WASMOS_ERR_CBOR_TYPE;
    }
    /* cbor_value_map_find_value compares a NUL-terminated key, so a key with a
     * NUL inside could match a shorter text key: such a key matches none. */
    for (uint32_t i = 0; i < len; ++i) {
        if (key[i] == '\0') {
            return WASMOS_ERR_CBOR_NO_KEY;
        }
    }
    char* want = (char*)malloc((size_t)len + 1u);
    if (!want) {
        return WASMOS_NOMEM;
    }
    if (len != 0u) {
        memcpy(want, key, len);
    }
    want[len] = '\0';
    CborValue value;
    CborError err = cbor_value_map_find_value(map, want, &value);
    free(want);
    if (err != CborNoError) {
        return cbor_code(err);
    }
    if (!cbor_value_is_valid(&value)) {
        return WASMOS_ERR_CBOR_NO_KEY;
    }
    /* `value` iterates the same map, so leave steps out of it. */
    reader->stack[reader->depth] = value;
    return WASMOS_ERR_NONE;
}

int32_t wasmos_cbor_reader_length(const wasmos_cbor_reader_t* reader, uint32_t* out) {
    if (!reader || !out) {
        return WASMOS_INVAL;
    }
    const CborValue* it = reader_at(reader);
    size_t n = 0;
    CborError err;
    if (cbor_value_at_end(it)) {
        return WASMOS_ERR_CBOR_TYPE;
    } else if (cbor_value_is_array(it)) {
        err = cbor_value_get_array_length(it, &n);
    } else if (cbor_value_is_map(it)) {
        err = cbor_value_get_map_length(it, &n);
    } else if (cbor_value_is_text_string(it) || cbor_value_is_byte_string(it)) {
        err = cbor_value_calculate_string_length(it, &n);
    } else {
        return WASMOS_ERR_CBOR_TYPE;
    }
    if (err == CborNoError && n > UINT32_MAX) {
        return WASMOS_ERR_CBOR_RANGE;
    }
    if (err == CborNoError) {
        *out = (uint32_t)n;
    }
    return cbor_code(err);
}

int32_t wasmos_cbor_reader_get_uint(const wasmos_cbor_reader_t* reader, uint64_t* out) {
    if (!reader || !out) {
        return WASMOS_INVAL;
    }
    const CborValue* it = reader_at(reader);
    if (cbor_value_at_end(it) || !cbor_value_is_unsigned_integer(it)) {
        return WASMOS_ERR_CBOR_TYPE;
    }
    return cbor_code(cbor_value_get_uint64(it, out));
}

int32_t wasmos_cbor_reader_get_int(const wasmos_cbor_reader_t* reader, int64_t* out) {
    if (!reader || !out) {
        return WASMOS_INVAL;
    }
    const CborValue* it = reader_at(reader);
    if (cbor_value_at_end(it) || !cbor_value_is_integer(it)) {
        return WASMOS_ERR_CBOR_TYPE;
    }
    /* cbor_value_get_int64_checked reports a value outside int64_t as
     * CborErrorDataTooLarge. */
    return cbor_code(cbor_value_get_int64_checked(it, out));
}

int32_t wasmos_cbor_reader_get_bool(const wasmos_cbor_reader_t* reader, int32_t* out) {
    if (!reader || !out) {
        return WASMOS_INVAL;
    }
    const CborValue* it = reader_at(reader);
    bool value = false;
    if (cbor_value_at_end(it) || !cbor_value_is_boolean(it)) {
        return WASMOS_ERR_CBOR_TYPE;
    }
    CborError err = cbor_value_get_boolean(it, &value);
    if (err == CborNoError) {
        *out = value ? 1 : 0;
    }
    return cbor_code(err);
}

int32_t wasmos_cbor_reader_get_tag(const wasmos_cbor_reader_t* reader, uint64_t* out) {
    if (!reader || !out) {
        return WASMOS_INVAL;
    }
    const CborValue* it = reader_at(reader);
    if (cbor_value_at_end(it) || !cbor_value_is_tag(it)) {
        return WASMOS_ERR_CBOR_TYPE;
    }
    CborTag tag = 0;
    CborError err = cbor_value_get_tag(it, &tag);
    if (err == CborNoError) {
        *out = tag;
    }
    return cbor_code(err);
}

/* Copies the current string, text or bytes as `text` says, into `out`. */
static int32_t reader_copy_string(const wasmos_cbor_reader_t* reader, int text, void* out,
                                  uint32_t cap, uint32_t* len) {
    if (!reader || !len || (!out && cap != 0u)) {
        return WASMOS_INVAL;
    }
    const CborValue* it = reader_at(reader);
    if (cbor_value_at_end(it) ||
        !(text ? cbor_value_is_text_string(it) : cbor_value_is_byte_string(it))) {
        return WASMOS_ERR_CBOR_TYPE;
    }
    size_t n = 0;
    CborError err = cbor_value_calculate_string_length(it, &n);
    if (err != CborNoError) {
        return cbor_code(err);
    }
    if (n > UINT32_MAX) {
        return WASMOS_ERR_CBOR_RANGE;
    }
    *len = (uint32_t)n;
    if (n > cap) {
        return WASMOS_ERR_CBOR_NO_SPACE;
    }
    if (n == 0u) {
        if (cap != 0u && text) {
            ((char*)out)[0] = '\0';
        }
        return WASMOS_ERR_NONE;
    }
    /* TinyCBOR writes the NUL after the string when `room` leaves space. */
    size_t room = cap;
    err = text ? cbor_value_copy_text_string(it, (char*)out, &room, NULL)
               : cbor_value_copy_byte_string(it, (uint8_t*)out, &room, NULL);
    return cbor_code(err);
}

int32_t wasmos_cbor_reader_get_text(const wasmos_cbor_reader_t* reader, char* out, uint32_t cap,
                                    uint32_t* len) {
    return reader_copy_string(reader, 1, out, cap, len);
}

int32_t wasmos_cbor_reader_get_bytes(const wasmos_cbor_reader_t* reader, uint8_t* out, uint32_t cap,
                                     uint32_t* len) {
    return reader_copy_string(reader, 0, out, cap, len);
}

/* ---- writer ------------------------------------------------------------------ */

/* CborEncoderWriteFunction: appends to the writer's buffer, doubling it when
 * full. `token` is the writer. */
static CborError writer_append(void* token, const void* data, size_t len,
                               CborEncoderAppendType type) {
    (void)type;
    wasmos_cbor_writer_t* w = (wasmos_cbor_writer_t*)token;
    if (len > UINT32_MAX - w->len) {
        return CborErrorOutOfMemory;
    }
    if (w->len + len > w->cap) {
        uint64_t cap = w->cap ? w->cap : 64u;
        while (cap < (uint64_t)w->len + len) {
            cap *= 2u;
        }
        if (cap > UINT32_MAX) {
            cap = UINT32_MAX;
        }
        uint8_t* grown = (uint8_t*)realloc(w->buf, (size_t)cap);
        if (!grown) {
            return CborErrorOutOfMemory;
        }
        w->buf = grown;
        w->cap = (uint32_t)cap;
    }
    memcpy(w->buf + w->len, data, len);
    w->len += (uint32_t)len;
    return CborNoError;
}

int32_t wasmos_cbor_writer_new(wasmos_cbor_writer_t** out) {
    if (!out) {
        return WASMOS_INVAL;
    }
    wasmos_cbor_writer_t* w = (wasmos_cbor_writer_t*)calloc(1u, sizeof(*w));
    if (!w) {
        *out = NULL;
        return WASMOS_NOMEM;
    }
    cbor_encoder_init_writer(&w->stack[0], writer_append, w);
    *out = w;
    return WASMOS_ERR_NONE;
}

void wasmos_cbor_writer_free(wasmos_cbor_writer_t* writer) {
    if (writer) {
        free(writer->buf);
        free(writer);
    }
}

int32_t wasmos_cbor_writer_data(const wasmos_cbor_writer_t* writer, const uint8_t** data,
                                uint32_t* len) {
    if (!writer || !data || !len) {
        return WASMOS_INVAL;
    }
    *data = writer->buf;
    *len = writer->len;
    return WASMOS_ERR_NONE;
}

/* The writer's code for `err`, which spends the writer when it is not 0. */
static int32_t writer_result(wasmos_cbor_writer_t* w, CborError err) {
    int32_t rc = cbor_code(err);
    if (rc != WASMOS_ERR_NONE) {
        w->error = rc;
    }
    return rc;
}

/* The writer's code for appending one whole value at the current level: the
 * tags pending there now have their value. */
static int32_t writer_value(wasmos_cbor_writer_t* w, CborError err) {
    int32_t rc = writer_result(w, err);
    if (rc == WASMOS_ERR_NONE) {
        writer_level_t* l = &w->level[w->depth];
        w->nest -= l->tags;
        l->tags = 0u;
        l->values++;
    }
    return rc;
}

/* The encoder items are appended through, or NULL with *rc set when the
 * writer is NULL or spent. */
static CborEncoder* writer_at(wasmos_cbor_writer_t* w, int32_t* rc) {
    if (!w) {
        *rc = WASMOS_INVAL;
        return NULL;
    }
    if (w->error != 0) {
        *rc = w->error;
        return NULL;
    }
    return &w->stack[w->depth];
}

int32_t wasmos_cbor_writer_put_uint(wasmos_cbor_writer_t* writer, uint64_t value) {
    int32_t rc = 0;
    CborEncoder* e = writer_at(writer, &rc);
    return e ? writer_value(writer, cbor_encode_uint(e, value)) : rc;
}

int32_t wasmos_cbor_writer_put_int(wasmos_cbor_writer_t* writer, int64_t value) {
    int32_t rc = 0;
    CborEncoder* e = writer_at(writer, &rc);
    return e ? writer_value(writer, cbor_encode_int(e, value)) : rc;
}

int32_t wasmos_cbor_writer_put_bool(wasmos_cbor_writer_t* writer, int32_t value) {
    int32_t rc = 0;
    CborEncoder* e = writer_at(writer, &rc);
    return e ? writer_value(writer, cbor_encode_boolean(e, value != 0)) : rc;
}

int32_t wasmos_cbor_writer_put_null(wasmos_cbor_writer_t* writer) {
    int32_t rc = 0;
    CborEncoder* e = writer_at(writer, &rc);
    return e ? writer_value(writer, cbor_encode_null(e)) : rc;
}

int32_t wasmos_cbor_writer_put_tag(wasmos_cbor_writer_t* writer, uint64_t tag) {
    int32_t rc = 0;
    CborEncoder* e = writer_at(writer, &rc);
    if (!e) {
        return rc;
    }
    if (writer->nest >= WASMOS_CBOR_MAX_DEPTH) {
        return WASMOS_ERR_CBOR_TOO_DEEP;
    }
    rc = writer_result(writer, cbor_encode_tag(e, tag));
    if (rc == WASMOS_ERR_NONE) {
        writer->level[writer->depth].tags++;
        writer->nest++;
    }
    return rc;
}

int32_t wasmos_cbor_writer_put_text(wasmos_cbor_writer_t* writer, const char* text, uint32_t len) {
    int32_t rc = 0;
    if (!text && len != 0u) {
        return WASMOS_INVAL;
    }
    CborEncoder* e = writer_at(writer, &rc);
    return e ? writer_value(writer, cbor_encode_text_string(e, text ? text : "", len)) : rc;
}

int32_t wasmos_cbor_writer_put_bytes(wasmos_cbor_writer_t* writer, const uint8_t* bytes,
                                     uint32_t len) {
    int32_t rc = 0;
    static const uint8_t k_empty[1] = {0};
    if (!bytes && len != 0u) {
        return WASMOS_INVAL;
    }
    CborEncoder* e = writer_at(writer, &rc);
    return e ? writer_value(writer, cbor_encode_byte_string(e, bytes ? bytes : k_empty, len)) : rc;
}

/* Begins an array, or a map when `map` is set, of `count` items or pairs. */
static int32_t writer_begin(wasmos_cbor_writer_t* writer, uint32_t count, int map) {
    int32_t rc = 0;
    CborEncoder* e = writer_at(writer, &rc);
    if (!e) {
        return rc;
    }
    /* TinyCBOR counts a definite map's keys and values down in one size_t,
     * 32 bits on wasm32: 2^31 pairs or more would wrap it. */
    if (map && count != WASMOS_CBOR_INDEFINITE && count >= 0x80000000u) {
        return WASMOS_ERR_CBOR_RANGE;
    }
    if (writer->nest >= WASMOS_CBOR_MAX_DEPTH) {
        return WASMOS_ERR_CBOR_TOO_DEEP;
    }
    size_t n = count == WASMOS_CBOR_INDEFINITE ? CborIndefiniteLength : (size_t)count;
    CborEncoder* inner = &writer->stack[writer->depth + 1u];
    CborError err =
        map ? cbor_encoder_create_map(e, inner, n) : cbor_encoder_create_array(e, inner, n);
    rc = writer_result(writer, err);
    if (rc == WASMOS_ERR_NONE) {
        /* The container is its level's value; the tags before it stay open
         * with it, and close when it does. */
        writer_level_t* outer = &writer->level[writer->depth];
        uint32_t cost = 1u + outer->tags;
        outer->tags = 0u;
        outer->values++;
        writer->depth++;
        writer->nest++;
        writer->level[writer->depth] = (writer_level_t){0u, 0u, cost, map};
    }
    return rc;
}

int32_t wasmos_cbor_writer_begin_array(wasmos_cbor_writer_t* writer, uint32_t count) {
    return writer_begin(writer, count, 0);
}

int32_t wasmos_cbor_writer_begin_map(wasmos_cbor_writer_t* writer, uint32_t count) {
    return writer_begin(writer, count, 1);
}

int32_t wasmos_cbor_writer_end(wasmos_cbor_writer_t* writer) {
    int32_t rc = 0;
    if (!writer_at(writer, &rc)) {
        return rc;
    }
    if (writer->depth == 0u) {
        return WASMOS_ERR_CBOR_NOT_IN_CONTAINER;
    }
    const writer_level_t* l = &writer->level[writer->depth];
    /* A tag without its value, or a map key without its value, would leave
     * the container malformed; TinyCBOR checks only a definite count. */
    if (l->tags != 0u || (l->map && (l->values & 1u) != 0u)) {
        writer->error = WASMOS_ERR_CBOR_COUNT;
        return WASMOS_ERR_CBOR_COUNT;
    }
    CborError err = cbor_encoder_close_container(&writer->stack[writer->depth - 1u],
                                                 &writer->stack[writer->depth]);
    writer->nest -= l->cost;
    writer->depth--;
    return writer_result(writer, err);
}
