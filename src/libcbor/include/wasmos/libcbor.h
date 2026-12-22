#ifndef WASMOS_LIBCBOR_H
#define WASMOS_LIBCBOR_H

/* libcbor.h - a CBOR (RFC 8949) reader and writer over TinyCBOR (libs/tinycbor),
 * behind opaque handles, so that a caller in any language reads and writes
 * CBOR without laying out TinyCBOR's CborParser, CborValue or CborEncoder.
 *
 * Shared as libcbor.wlp (docs/architecture/41-dynamic-libraries.md): a -pie C
 * module links -lcbor, a fixed-layout main module in another language names
 * libcbor.wlp in its manifest's [libraries] needed and declares these functions
 * as `env` imports (the bindings in the SDK's share/wasmos). A statically linked
 * C module links -lcbor from libcbor.a, which carries TinyCBOR itself.
 *
 * Every function returns WASMOS_ERR_NONE (0) or a negative packed code: the
 * WASMOS_ERR_CBOR_* codes (abi/errors.yaml, domain cbor), WASMOS_INVAL for a
 * NULL argument, WASMOS_NOMEM. TinyCBOR is built without floating point:
 * a float is read as WASMOS_CBOR_FLOAT and has no getter, and none is
 * written.
 *
 * A handle belongs to one thread of control at a time. */

#include <stdint.h>

/* The deepest arrays, maps and tags nest, the top-level item counting as
 * depth 0: each array, map or tag puts what it holds one level deeper. The
 * reader refuses a document deeper than this (WASMOS_ERR_CBOR_TOO_DEEP), the
 * writer a begin or tag past it. It is the app manifest reader's limit as
 * well (wasmos/wap_meta.h), which is built on the same TinyCBOR. */
#define WASMOS_CBOR_MAX_DEPTH 8u

/* An array or map of indefinite length, for wasmos_cbor_writer_begin_*. */
#define WASMOS_CBOR_INDEFINITE 0xFFFFFFFFu

/* The type of the reader's current item (wasmos_cbor_reader_type). */
#define WASMOS_CBOR_END 0        /* no item: the end of an array or map, or of the input */
#define WASMOS_CBOR_UINT 1       /* an unsigned integer (major type 0) */
#define WASMOS_CBOR_NEGINT 2     /* a negative integer (major type 1) */
#define WASMOS_CBOR_BYTES 3      /* a byte string */
#define WASMOS_CBOR_TEXT 4       /* a UTF-8 text string */
#define WASMOS_CBOR_ARRAY 5      /* an array */
#define WASMOS_CBOR_MAP 6        /* a map: its items alternate key, value */
#define WASMOS_CBOR_TAG 7        /* a tag; the tagged item follows it */
#define WASMOS_CBOR_BOOL 8       /* false or true */
#define WASMOS_CBOR_NULL 9       /* null */
#define WASMOS_CBOR_UNDEFINED 10 /* undefined */
#define WASMOS_CBOR_SIMPLE 11    /* another simple value */
#define WASMOS_CBOR_FLOAT 12     /* a half-, single- or double-precision float */

typedef struct wasmos_cbor_reader wasmos_cbor_reader_t;
typedef struct wasmos_cbor_writer wasmos_cbor_writer_t;

/* ---- reader ------------------------------------------------------------------
 * A reader walks one top-level item of a buffer that it validates whole when it
 * is made, so no later call can find it malformed. Its position is one item:
 * the getters read that item without moving; next steps over it, whole arrays
 * and maps included; enter steps into an array or map and leave out of it,
 * skipping what is left. The buffer is the caller's and must outlive the
 * reader. */

/* Makes a reader over the `len` bytes at `buf`, which hold exactly one item,
 * positioned at that item. WASMOS_ERR_CBOR_MALFORMED or _TOO_DEEP name what is
 * wrong with the buffer. */
int32_t wasmos_cbor_reader_new(const uint8_t* buf, uint32_t len, wasmos_cbor_reader_t** out);

/* Frees a reader; NULL is ignored. */
void wasmos_cbor_reader_free(wasmos_cbor_reader_t* reader);

/* The type of the current item, a WASMOS_CBOR_* value; WASMOS_CBOR_END when
 * there is none, or for a NULL reader. */
int32_t wasmos_cbor_reader_type(const wasmos_cbor_reader_t* reader);

/* Steps over the current item, and every item in it when it is an array or
 * map. WASMOS_ERR_CBOR_END when there is no current item. */
int32_t wasmos_cbor_reader_next(wasmos_cbor_reader_t* reader);

/* Steps into the current array or map, to its first item (WASMOS_CBOR_END
 * when it is empty). WASMOS_ERR_CBOR_TYPE when the current item is neither. */
int32_t wasmos_cbor_reader_enter(wasmos_cbor_reader_t* reader);

/* Steps out of the array or map last entered, to the item after it, skipping
 * the items not yet read. WASMOS_ERR_CBOR_NOT_IN_CONTAINER at the top level. */
int32_t wasmos_cbor_reader_leave(wasmos_cbor_reader_t* reader);

/* Moves to the value under the text key `key` (`len` bytes, not
 * NUL-terminated) of the map the reader is in, searching it from its start, so
 * the keys of one entered map are found in any order; leave steps out of the
 * map as after enter. WASMOS_ERR_CBOR_NOT_IN_CONTAINER at the top level,
 * WASMOS_ERR_CBOR_TYPE inside an array, WASMOS_ERR_CBOR_NO_KEY when the map
 * has no such key; the position is then unchanged. */
int32_t wasmos_cbor_reader_find(wasmos_cbor_reader_t* reader, const char* key, uint32_t len);

/* The number of items of the current array, of key-value pairs of the current
 * map, or of bytes of the current text or byte string.
 * WASMOS_ERR_CBOR_TYPE for another item, WASMOS_ERR_CBOR_UNKNOWN_LENGTH for an
 * array or map of indefinite length. */
int32_t wasmos_cbor_reader_length(const wasmos_cbor_reader_t* reader, uint32_t* out);

/* The current unsigned integer. WASMOS_ERR_CBOR_TYPE for another item. */
int32_t wasmos_cbor_reader_get_uint(const wasmos_cbor_reader_t* reader, uint64_t* out);

/* The current integer, unsigned or negative. WASMOS_ERR_CBOR_RANGE when it
 * does not fit an int64_t, WASMOS_ERR_CBOR_TYPE for another item. */
int32_t wasmos_cbor_reader_get_int(const wasmos_cbor_reader_t* reader, int64_t* out);

/* The current false or true, as 0 or 1. WASMOS_ERR_CBOR_TYPE for another
 * item. */
int32_t wasmos_cbor_reader_get_bool(const wasmos_cbor_reader_t* reader, int32_t* out);

/* The current tag's number. WASMOS_ERR_CBOR_TYPE for another item. */
int32_t wasmos_cbor_reader_get_tag(const wasmos_cbor_reader_t* reader, uint64_t* out);

/* Copies the current text string into `out` (`cap` bytes) and sets *len to
 * its length in bytes; a NUL follows it when `cap` leaves room.
 * WASMOS_ERR_CBOR_NO_SPACE, with *len set and nothing copied, when `cap` is
 * shorter than the string; WASMOS_ERR_CBOR_TYPE for another item. */
int32_t wasmos_cbor_reader_get_text(const wasmos_cbor_reader_t* reader, char* out, uint32_t cap,
                                    uint32_t* len);

/* wasmos_cbor_reader_get_text for the current byte string. */
int32_t wasmos_cbor_reader_get_bytes(const wasmos_cbor_reader_t* reader, uint8_t* out, uint32_t cap,
                                     uint32_t* len);

/* ---- writer ------------------------------------------------------------------
 * A writer appends items to a buffer it owns and grows. Items go into the array
 * or map last begun, or the top level; a map takes its keys and values as
 * alternating items. */

/* Makes an empty writer. */
int32_t wasmos_cbor_writer_new(wasmos_cbor_writer_t** out);

/* Frees a writer and its buffer; NULL is ignored. */
void wasmos_cbor_writer_free(wasmos_cbor_writer_t* writer);

/* The bytes written so far: *data stays valid until the next call on the
 * writer. */
int32_t wasmos_cbor_writer_data(const wasmos_cbor_writer_t* writer, const uint8_t** data,
                                uint32_t* len);

/* Append one item. A definite-length array or map that receives another
 * number of items than it was begun with is refused when it is ended
 * (wasmos_cbor_writer_end). put_tag tags the item appended next, and the two
 * are one item; WASMOS_ERR_CBOR_TOO_DEEP when the tag would nest past
 * WASMOS_CBOR_MAX_DEPTH, which does not spend the writer. */
int32_t wasmos_cbor_writer_put_uint(wasmos_cbor_writer_t* writer, uint64_t value);
int32_t wasmos_cbor_writer_put_int(wasmos_cbor_writer_t* writer, int64_t value);
int32_t wasmos_cbor_writer_put_bool(wasmos_cbor_writer_t* writer, int32_t value);
int32_t wasmos_cbor_writer_put_null(wasmos_cbor_writer_t* writer);
int32_t wasmos_cbor_writer_put_tag(wasmos_cbor_writer_t* writer, uint64_t tag);
int32_t wasmos_cbor_writer_put_text(wasmos_cbor_writer_t* writer, const char* text, uint32_t len);
int32_t wasmos_cbor_writer_put_bytes(wasmos_cbor_writer_t* writer, const uint8_t* bytes,
                                     uint32_t len);

/* Begins an array of `count` items, or a map of `count` key-value pairs;
 * WASMOS_CBOR_INDEFINITE for an indefinite length. Items appended until the
 * matching wasmos_cbor_writer_end go into it. WASMOS_ERR_CBOR_TOO_DEEP past
 * WASMOS_CBOR_MAX_DEPTH, WASMOS_ERR_CBOR_RANGE for a definite map of 2^31
 * pairs or more; neither spends the writer. */
int32_t wasmos_cbor_writer_begin_array(wasmos_cbor_writer_t* writer, uint32_t count);
int32_t wasmos_cbor_writer_begin_map(wasmos_cbor_writer_t* writer, uint32_t count);

/* Ends the array or map last begun. WASMOS_ERR_CBOR_COUNT when a definite one
 * holds another number of items than it was begun with, when a map ends on a
 * key without its value, or when a tag waits for its item (the writer is then
 * spent: every later call but free and data fails with the same code),
 * WASMOS_ERR_CBOR_NOT_IN_CONTAINER when none is open. */
int32_t wasmos_cbor_writer_end(wasmos_cbor_writer_t* writer);

#endif /* WASMOS_LIBCBOR_H */
