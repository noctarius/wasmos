/* Host unit test for libcbor (src/libcbor/include/wasmos/libcbor.h), the CBOR
 * reader and writer libcbor.wlp exports to every language.
 *
 * These cases pin the header's contract: what a writer's items read back as,
 * how a reader moves (next, enter, leave, find), the packed code each refusal
 * answers and that a refused call leaves the position where it was, the
 * nesting bound both sides keep, and the writer's count check at end, after
 * which the writer is spent.
 *
 * libcbor.c is compiled into this binary with TinyCBOR (libs/tinycbor), built
 * as libcbor.wlp builds it (CBOR_NO_FLOATING_POINT,
 * CBOR_PARSER_MAX_RECURSIONS=9). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_shuffle.h"
#include "wasmos/api.h"
#include "wasmos/libcbor.h"

static int g_failures;
static int g_checks;

static void expect(int cond, const char* what) {
    g_checks++;
    if (!cond) {
        g_failures++;
        printf("[fail] %s\n", what);
    }
}

/* The wasm libc's assert.h, which TinyCBOR includes here, reports through this. */
void wasmos_assert_fail(const char* expr, const char* file, int line) {
    printf("[fail] assertion %s at %s:%d\n", expr, file, line);
    abort();
}

/* A finished writer's bytes, copied out so the writer can be freed. */
typedef struct {
    uint8_t bytes[256];
    uint32_t len;
} encoded_t;

static void take(wasmos_cbor_writer_t* w, encoded_t* out) {
    const uint8_t* data = NULL;
    out->len = 0;
    expect(wasmos_cbor_writer_data(w, &data, &out->len) == WASMOS_ERR_NONE, "writer data");
    expect(out->len <= sizeof(out->bytes), "encoding fits the test buffer");
    if (out->len <= sizeof(out->bytes)) {
        memcpy(out->bytes, data, out->len);
    }
    wasmos_cbor_writer_free(w);
}

/* {"n": 42, "s": "hi", "list": [1, 2]} */
static void write_sample(encoded_t* out) {
    wasmos_cbor_writer_t* w = NULL;
    expect(wasmos_cbor_writer_new(&w) == WASMOS_ERR_NONE, "writer new");
    expect(wasmos_cbor_writer_begin_map(w, 3u) == WASMOS_ERR_NONE, "begin map");
    expect(wasmos_cbor_writer_put_text(w, "n", 1u) == WASMOS_ERR_NONE, "key n");
    expect(wasmos_cbor_writer_put_uint(w, 42u) == WASMOS_ERR_NONE, "value 42");
    expect(wasmos_cbor_writer_put_text(w, "s", 1u) == WASMOS_ERR_NONE, "key s");
    expect(wasmos_cbor_writer_put_text(w, "hi", 2u) == WASMOS_ERR_NONE, "value hi");
    expect(wasmos_cbor_writer_put_text(w, "list", 4u) == WASMOS_ERR_NONE, "key list");
    expect(wasmos_cbor_writer_begin_array(w, 2u) == WASMOS_ERR_NONE, "begin array");
    expect(wasmos_cbor_writer_put_uint(w, 1u) == WASMOS_ERR_NONE, "item 1");
    expect(wasmos_cbor_writer_put_uint(w, 2u) == WASMOS_ERR_NONE, "item 2");
    expect(wasmos_cbor_writer_end(w) == WASMOS_ERR_NONE, "end array");
    expect(wasmos_cbor_writer_end(w) == WASMOS_ERR_NONE, "end map");
    take(w, out);
}

static void test_every_scalar_reads_back_as_written(void) {
    static const uint8_t blob[3] = {0x00, 0xff, 0x7f};
    wasmos_cbor_writer_t* w = NULL;
    expect(wasmos_cbor_writer_new(&w) == WASMOS_ERR_NONE, "writer new");
    expect(wasmos_cbor_writer_begin_array(w, 8u) == WASMOS_ERR_NONE, "begin array");
    wasmos_cbor_writer_put_uint(w, UINT64_MAX);
    wasmos_cbor_writer_put_int(w, -5);
    wasmos_cbor_writer_put_bool(w, 1);
    wasmos_cbor_writer_put_null(w);
    wasmos_cbor_writer_put_tag(w, 24u);
    wasmos_cbor_writer_put_bytes(w, blob, sizeof(blob));
    wasmos_cbor_writer_put_text(w, "", 0u);
    wasmos_cbor_writer_put_int(w, INT64_MIN);
    wasmos_cbor_writer_put_uint(w, 7u);
    expect(wasmos_cbor_writer_end(w) == WASMOS_ERR_NONE,
           "end array of 8 items (a tag and its item are one)");
    encoded_t e;
    take(w, &e);

    wasmos_cbor_reader_t* r = NULL;
    expect(wasmos_cbor_reader_new(e.bytes, e.len, &r) == WASMOS_ERR_NONE, "reader new");
    uint32_t n = 0;
    expect(wasmos_cbor_reader_type(r) == WASMOS_CBOR_ARRAY, "an array");
    expect(wasmos_cbor_reader_length(r, &n) == WASMOS_ERR_NONE && n == 8u, "of 8 items");
    expect(wasmos_cbor_reader_enter(r) == WASMOS_ERR_NONE, "enter");

    uint64_t u = 0;
    int64_t i = 0;
    int32_t b = 0;
    expect(wasmos_cbor_reader_type(r) == WASMOS_CBOR_UINT, "uint type");
    expect(wasmos_cbor_reader_get_uint(r, &u) == WASMOS_ERR_NONE && u == UINT64_MAX, "uint max");
    expect(wasmos_cbor_reader_get_int(r, &i) == WASMOS_ERR_CBOR_RANGE,
           "a uint above INT64_MAX is out of an int64's range");
    wasmos_cbor_reader_next(r);
    expect(wasmos_cbor_reader_type(r) == WASMOS_CBOR_NEGINT, "negint type");
    expect(wasmos_cbor_reader_get_int(r, &i) == WASMOS_ERR_NONE && i == -5, "-5");
    expect(wasmos_cbor_reader_get_uint(r, &u) == WASMOS_ERR_CBOR_TYPE, "a negint is no uint");
    wasmos_cbor_reader_next(r);
    expect(wasmos_cbor_reader_get_bool(r, &b) == WASMOS_ERR_NONE && b == 1, "true");
    wasmos_cbor_reader_next(r);
    expect(wasmos_cbor_reader_type(r) == WASMOS_CBOR_NULL, "null");
    wasmos_cbor_reader_next(r);
    expect(wasmos_cbor_reader_get_tag(r, &u) == WASMOS_ERR_NONE && u == 24u, "tag 24");
    wasmos_cbor_reader_next(r);
    expect(wasmos_cbor_reader_type(r) == WASMOS_CBOR_BYTES, "the tagged item follows its tag");
    uint8_t got[8] = {0};
    expect(wasmos_cbor_reader_get_bytes(r, got, sizeof(got), &n) == WASMOS_ERR_NONE && n == 3u &&
               memcmp(got, blob, 3u) == 0,
           "bytes");
    wasmos_cbor_reader_next(r);
    char text[4] = {'x', 'x', 'x', 'x'};
    expect(wasmos_cbor_reader_get_text(r, text, sizeof(text), &n) == WASMOS_ERR_NONE && n == 0u &&
               text[0] == '\0',
           "an empty text, NUL-terminated");
    wasmos_cbor_reader_next(r);
    expect(wasmos_cbor_reader_get_int(r, &i) == WASMOS_ERR_NONE && i == INT64_MIN, "int64 min");
    wasmos_cbor_reader_next(r);
    expect(wasmos_cbor_reader_get_uint(r, &u) == WASMOS_ERR_NONE && u == 7u, "7");
    wasmos_cbor_reader_next(r);
    expect(wasmos_cbor_reader_type(r) == WASMOS_CBOR_END, "the end of the array");
    expect(wasmos_cbor_reader_next(r) == WASMOS_ERR_CBOR_END, "no step past the end");
    expect(wasmos_cbor_reader_leave(r) == WASMOS_ERR_NONE, "leave");
    expect(wasmos_cbor_reader_type(r) == WASMOS_CBOR_END, "the end of the input");
    expect(wasmos_cbor_reader_leave(r) == WASMOS_ERR_CBOR_NOT_IN_CONTAINER,
           "no leave at the top level");
    wasmos_cbor_reader_free(r);
}

static void test_find_reaches_keys_in_any_order(void) {
    encoded_t e;
    write_sample(&e);
    wasmos_cbor_reader_t* r = NULL;
    expect(wasmos_cbor_reader_new(e.bytes, e.len, &r) == WASMOS_ERR_NONE, "reader new");
    expect(wasmos_cbor_reader_find(r, "n", 1u) == WASMOS_ERR_CBOR_NOT_IN_CONTAINER,
           "find at the top level is refused");
    expect(wasmos_cbor_reader_type(r) == WASMOS_CBOR_MAP, "and leaves the reader at the map");
    expect(wasmos_cbor_reader_enter(r) == WASMOS_ERR_NONE, "enter");

    uint32_t len = 0;
    uint64_t u = 0;
    char text[8];
    expect(wasmos_cbor_reader_find(r, "list", 4u) == WASMOS_ERR_NONE, "the last key");
    expect(wasmos_cbor_reader_type(r) == WASMOS_CBOR_ARRAY, "is at its value");
    expect(wasmos_cbor_reader_find(r, "s", 1u) == WASMOS_ERR_NONE, "a key before it");
    expect(wasmos_cbor_reader_get_text(r, text, sizeof(text), &len) == WASMOS_ERR_NONE &&
               len == 2u && strcmp(text, "hi") == 0,
           "reads \"hi\"");
    expect(wasmos_cbor_reader_find(r, "n", 1u) == WASMOS_ERR_NONE, "the first key");
    expect(wasmos_cbor_reader_get_uint(r, &u) == WASMOS_ERR_NONE && u == 42u, "reads 42");
    expect(wasmos_cbor_reader_find(r, "nope", 4u) == WASMOS_ERR_CBOR_NO_KEY, "a missing key");
    expect(wasmos_cbor_reader_get_uint(r, &u) == WASMOS_ERR_NONE && u == 42u,
           "leaves the position unchanged");
    expect(wasmos_cbor_reader_find(r, "s\0x", 3u) == WASMOS_ERR_CBOR_NO_KEY,
           "a key with a NUL inside matches no shorter key");
    expect(wasmos_cbor_reader_find(r, "lis", 3u) == WASMOS_ERR_CBOR_NO_KEY,
           "a prefix of a key is not the key");

    expect(wasmos_cbor_reader_find(r, "list", 4u) == WASMOS_ERR_NONE, "back to the list");
    expect(wasmos_cbor_reader_enter(r) == WASMOS_ERR_NONE, "enter the list");
    expect(wasmos_cbor_reader_find(r, "n", 1u) == WASMOS_ERR_CBOR_TYPE,
           "find inside an array is refused");
    expect(wasmos_cbor_reader_get_uint(r, &u) == WASMOS_ERR_NONE && u == 1u,
           "and leaves the position unchanged");
    expect(wasmos_cbor_reader_leave(r) == WASMOS_ERR_NONE, "leave the list");
    expect(wasmos_cbor_reader_leave(r) == WASMOS_ERR_NONE, "leave the map");
    expect(wasmos_cbor_reader_type(r) == WASMOS_CBOR_END, "past the map");
    wasmos_cbor_reader_free(r);
}

static void test_next_steps_over_a_whole_container(void) {
    encoded_t e;
    write_sample(&e);
    wasmos_cbor_reader_t* r = NULL;
    expect(wasmos_cbor_reader_new(e.bytes, e.len, &r) == WASMOS_ERR_NONE, "reader new");
    uint32_t pairs = 0;
    expect(wasmos_cbor_reader_length(r, &pairs) == WASMOS_ERR_NONE && pairs == 3u,
           "a map's length counts its pairs");
    expect(wasmos_cbor_reader_enter(r) == WASMOS_ERR_NONE, "enter");
    int items = 0;
    while (wasmos_cbor_reader_type(r) != WASMOS_CBOR_END) {
        items++;
        expect(wasmos_cbor_reader_next(r) == WASMOS_ERR_NONE, "next");
    }
    expect(items == 6, "keys and values alternate; the list is one item");
    expect(wasmos_cbor_reader_enter(r) == WASMOS_ERR_CBOR_TYPE, "nothing to enter at the end");
    wasmos_cbor_reader_free(r);
}

static void test_text_longer_than_the_buffer_is_refused(void) {
    encoded_t e;
    write_sample(&e);
    wasmos_cbor_reader_t* r = NULL;
    wasmos_cbor_reader_new(e.bytes, e.len, &r);
    wasmos_cbor_reader_enter(r);
    wasmos_cbor_reader_find(r, "s", 1u);
    char text[2] = {'x', 'x'};
    uint32_t len = 0;
    expect(wasmos_cbor_reader_get_text(r, text, 1u, &len) == WASMOS_ERR_CBOR_NO_SPACE,
           "one byte for a two-byte text");
    expect(len == 2u && text[0] == 'x', "sets the length and copies nothing");
    expect(wasmos_cbor_reader_get_text(r, text, 2u, &len) == WASMOS_ERR_NONE && len == 2u &&
               memcmp(text, "hi", 2u) == 0,
           "exactly the text's length fits, without a NUL");
    uint32_t n = 0;
    expect(wasmos_cbor_reader_length(r, &n) == WASMOS_ERR_NONE && n == 2u,
           "a text's length counts its bytes");
    expect(wasmos_cbor_reader_get_bytes(r, (uint8_t*)text, 2u, &len) == WASMOS_ERR_CBOR_TYPE,
           "a text is no byte string");
    wasmos_cbor_reader_free(r);
}

static void test_a_wrong_item_count_spends_the_writer(void) {
    wasmos_cbor_writer_t* w = NULL;
    wasmos_cbor_writer_new(&w);
    expect(wasmos_cbor_writer_end(w) == WASMOS_ERR_CBOR_NOT_IN_CONTAINER, "no end without a begin");
    expect(wasmos_cbor_writer_begin_array(w, 2u) == WASMOS_ERR_NONE, "begin array of 2");
    expect(wasmos_cbor_writer_put_uint(w, 1u) == WASMOS_ERR_NONE, "one item");
    expect(wasmos_cbor_writer_end(w) == WASMOS_ERR_CBOR_COUNT, "ending after 1 of 2 items");
    expect(wasmos_cbor_writer_put_uint(w, 2u) == WASMOS_ERR_CBOR_COUNT,
           "a spent writer refuses a put");
    expect(wasmos_cbor_writer_begin_map(w, 0u) == WASMOS_ERR_CBOR_COUNT,
           "a spent writer refuses a begin");
    const uint8_t* data = NULL;
    uint32_t len = 0;
    expect(wasmos_cbor_writer_data(w, &data, &len) == WASMOS_ERR_NONE,
           "a spent writer still answers data");
    wasmos_cbor_writer_free(w);

    wasmos_cbor_writer_new(&w);
    wasmos_cbor_writer_begin_map(w, 1u);
    wasmos_cbor_writer_put_text(w, "a", 1u);
    wasmos_cbor_writer_put_uint(w, 1u);
    wasmos_cbor_writer_put_text(w, "b", 1u);
    wasmos_cbor_writer_put_uint(w, 2u);
    expect(wasmos_cbor_writer_end(w) == WASMOS_ERR_CBOR_COUNT, "two pairs in a map of one");
    wasmos_cbor_writer_free(w);
}

static void test_an_indefinite_container_has_no_length(void) {
    wasmos_cbor_writer_t* w = NULL;
    wasmos_cbor_writer_new(&w);
    wasmos_cbor_writer_begin_map(w, WASMOS_CBOR_INDEFINITE);
    wasmos_cbor_writer_put_text(w, "k", 1u);
    wasmos_cbor_writer_begin_array(w, WASMOS_CBOR_INDEFINITE);
    for (uint64_t i = 0; i < 40u; ++i) {
        wasmos_cbor_writer_put_uint(w, i * 1000u);
    }
    expect(wasmos_cbor_writer_end(w) == WASMOS_ERR_NONE, "end an indefinite array of any count");
    expect(wasmos_cbor_writer_end(w) == WASMOS_ERR_NONE, "end an indefinite map");
    encoded_t e;
    take(w, &e);
    expect(e.len > 64u, "the buffer grew past its first allocation");

    wasmos_cbor_reader_t* r = NULL;
    expect(wasmos_cbor_reader_new(e.bytes, e.len, &r) == WASMOS_ERR_NONE, "reader new");
    uint32_t n = 0;
    expect(wasmos_cbor_reader_length(r, &n) == WASMOS_ERR_CBOR_UNKNOWN_LENGTH,
           "an indefinite map has no length");
    wasmos_cbor_reader_enter(r);
    expect(wasmos_cbor_reader_find(r, "k", 1u) == WASMOS_ERR_NONE, "find in an indefinite map");
    wasmos_cbor_reader_enter(r);
    uint64_t u = 0;
    for (int i = 0; i < 39; ++i) {
        wasmos_cbor_reader_next(r);
    }
    expect(wasmos_cbor_reader_get_uint(r, &u) == WASMOS_ERR_NONE && u == 39000u, "the 40th item");
    wasmos_cbor_reader_free(r);
}

static void test_nesting_is_bounded_on_both_sides(void) {
    wasmos_cbor_writer_t* w = NULL;
    wasmos_cbor_writer_new(&w);
    for (uint32_t d = 0; d < WASMOS_CBOR_MAX_DEPTH; ++d) {
        expect(wasmos_cbor_writer_begin_array(w, 1u) == WASMOS_ERR_NONE, "begin up to the bound");
    }
    expect(wasmos_cbor_writer_begin_array(w, 1u) == WASMOS_ERR_CBOR_TOO_DEEP,
           "one level past the bound");
    wasmos_cbor_writer_free(w);

    /* Nine nested one-item arrays around 0: one level past the bound. */
    uint8_t deep[10];
    memset(deep, 0x81, 9u);
    deep[9] = 0x00;
    wasmos_cbor_reader_t* r = NULL;
    expect(wasmos_cbor_reader_new(deep, sizeof(deep), &r) == WASMOS_ERR_CBOR_TOO_DEEP,
           "a reader refuses input nested past the bound");
    expect(r == NULL, "and hands out no reader");
    expect(wasmos_cbor_reader_new(deep + 1, sizeof(deep) - 1u, &r) == WASMOS_ERR_NONE,
           "eight levels are read");
    for (uint32_t d = 0; d < WASMOS_CBOR_MAX_DEPTH; ++d) {
        expect(wasmos_cbor_reader_enter(r) == WASMOS_ERR_NONE, "enter each level");
    }
    expect(wasmos_cbor_reader_type(r) == WASMOS_CBOR_UINT, "to the innermost item");
    wasmos_cbor_reader_free(r);
}

static void test_a_map_ends_only_on_whole_pairs(void) {
    wasmos_cbor_writer_t* w = NULL;
    wasmos_cbor_writer_new(&w);
    wasmos_cbor_writer_begin_map(w, WASMOS_CBOR_INDEFINITE);
    wasmos_cbor_writer_put_text(w, "k", 1u);
    expect(wasmos_cbor_writer_end(w) == WASMOS_ERR_CBOR_COUNT,
           "an indefinite map ending on a key without its value");
    expect(wasmos_cbor_writer_put_null(w) == WASMOS_ERR_CBOR_COUNT, "spends the writer");
    wasmos_cbor_writer_free(w);

    wasmos_cbor_writer_new(&w);
    wasmos_cbor_writer_begin_map(w, WASMOS_CBOR_INDEFINITE);
    wasmos_cbor_writer_put_text(w, "k", 1u);
    wasmos_cbor_writer_begin_array(w, 0u);
    wasmos_cbor_writer_end(w);
    wasmos_cbor_writer_put_text(w, "t", 1u);
    wasmos_cbor_writer_put_tag(w, 1u);
    wasmos_cbor_writer_put_uint(w, 5u);
    expect(wasmos_cbor_writer_end(w) == WASMOS_ERR_NONE,
           "a container and a tagged item are one value each");
    encoded_t e;
    take(w, &e);
    wasmos_cbor_reader_t* r = NULL;
    expect(wasmos_cbor_reader_new(e.bytes, e.len, &r) == WASMOS_ERR_NONE, "and read back");
    wasmos_cbor_reader_free(r);
}

static void test_a_map_count_past_the_item_counter_is_refused(void) {
    wasmos_cbor_writer_t* w = NULL;
    wasmos_cbor_writer_new(&w);
    /* 2^31 pairs are 2^32 items: past what a 32-bit counter holds. */
    expect(wasmos_cbor_writer_begin_map(w, 0x80000000u) == WASMOS_ERR_CBOR_RANGE,
           "a map of 2^31 pairs");
    expect(wasmos_cbor_writer_end(w) == WASMOS_ERR_CBOR_NOT_IN_CONTAINER, "opens no map");
    expect(wasmos_cbor_writer_begin_map(w, 1u) == WASMOS_ERR_NONE, "and spends nothing");
    wasmos_cbor_writer_free(w);
}

static void test_a_tag_needs_its_item(void) {
    wasmos_cbor_writer_t* w = NULL;
    wasmos_cbor_writer_new(&w);
    wasmos_cbor_writer_begin_array(w, WASMOS_CBOR_INDEFINITE);
    wasmos_cbor_writer_put_tag(w, 1u);
    expect(wasmos_cbor_writer_end(w) == WASMOS_ERR_CBOR_COUNT, "an array ending on a bare tag");
    wasmos_cbor_writer_free(w);
}

static void test_tags_nest_like_containers(void) {
    wasmos_cbor_writer_t* w = NULL;
    wasmos_cbor_writer_new(&w);
    expect(wasmos_cbor_writer_put_tag(w, 1u) == WASMOS_ERR_NONE, "a tag opens a level");
    for (uint32_t d = 1; d < WASMOS_CBOR_MAX_DEPTH; ++d) {
        expect(wasmos_cbor_writer_begin_array(w, 1u) == WASMOS_ERR_NONE, "begin under the tag");
    }
    expect(wasmos_cbor_writer_begin_array(w, 1u) == WASMOS_ERR_CBOR_TOO_DEEP,
           "a tag and 8 arrays are past the bound");
    expect(wasmos_cbor_writer_put_tag(w, 2u) == WASMOS_ERR_CBOR_TOO_DEEP,
           "and so are a tag and 7 arrays and a tag");
    wasmos_cbor_writer_put_uint(w, 0u);
    for (uint32_t d = 1; d < WASMOS_CBOR_MAX_DEPTH; ++d) {
        expect(wasmos_cbor_writer_end(w) == WASMOS_ERR_NONE, "end");
    }
    encoded_t e;
    take(w, &e);
    wasmos_cbor_reader_t* r = NULL;
    expect(wasmos_cbor_reader_new(e.bytes, e.len, &r) == WASMOS_ERR_NONE,
           "a reader takes what the writer let through");
    wasmos_cbor_reader_free(r);
}

static void test_malformed_input_is_refused_whole(void) {
    static const uint8_t truncated[] = {0x82, 0x01};  /* [1, <missing>] */
    static const uint8_t trailing[] = {0x01, 0x02};   /* 1, then 2 */
    static const uint8_t bad_simple[] = {0xf8, 0x10}; /* a two-byte simple value below 32 */
    static const uint8_t stray_break[] = {0xff};
    wasmos_cbor_reader_t* r = NULL;
    expect(wasmos_cbor_reader_new(truncated, sizeof(truncated), &r) == WASMOS_ERR_CBOR_MALFORMED,
           "a truncated array");
    expect(wasmos_cbor_reader_new(trailing, sizeof(trailing), &r) == WASMOS_ERR_CBOR_MALFORMED,
           "bytes after the one item");
    expect(wasmos_cbor_reader_new(bad_simple, sizeof(bad_simple), &r) == WASMOS_ERR_CBOR_MALFORMED,
           "an illegal simple value");
    expect(wasmos_cbor_reader_new(stray_break, sizeof(stray_break), &r) ==
               WASMOS_ERR_CBOR_MALFORMED,
           "a break outside a container");
    expect(wasmos_cbor_reader_new(truncated, 0u, &r) == WASMOS_ERR_CBOR_MALFORMED, "no bytes");
    expect(wasmos_cbor_reader_new(NULL, 1u, &r) == WASMOS_INVAL, "a NULL buffer");
    expect(r == NULL, "no reader is handed out");
    expect(wasmos_cbor_reader_type(NULL) == WASMOS_CBOR_END, "a NULL reader has no item");
    wasmos_cbor_reader_free(NULL);
    wasmos_cbor_writer_free(NULL);
}

int main(void) {
    static const wasmos_test_void_case_t cases[] = {
        {"every scalar reads back as written", test_every_scalar_reads_back_as_written},
        {"find reaches keys in any order", test_find_reaches_keys_in_any_order},
        {"next steps over a whole container", test_next_steps_over_a_whole_container},
        {"text longer than the buffer is refused", test_text_longer_than_the_buffer_is_refused},
        {"a wrong item count spends the writer", test_a_wrong_item_count_spends_the_writer},
        {"an indefinite container has no length", test_an_indefinite_container_has_no_length},
        {"nesting is bounded on both sides", test_nesting_is_bounded_on_both_sides},
        {"malformed input is refused whole", test_malformed_input_is_refused_whole},
        {"a map ends only on whole pairs", test_a_map_ends_only_on_whole_pairs},
        {"a map count past the item counter is refused",
         test_a_map_count_past_the_item_counter_is_refused},
        {"a tag needs its item", test_a_tag_needs_its_item},
        {"tags nest like containers", test_tags_nest_like_containers},
    };
    const uint64_t seed = wasmos_test_run_all_void(cases, (int)(sizeof(cases) / sizeof(cases[0])));
    printf("test_libcbor: %d checks, %d failures\n", g_checks, g_failures);
    if (g_failures) {
        wasmos_test_report_seed(seed);
    }
    return g_failures == 0 ? 0 : 1;
}
