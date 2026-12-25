/* test_libtls_ca_store - the check libtls.wlp's system trust load makes of the
 * CA store the keyring writes into the caller's buffer
 * (src/libtls/facade/tls_ca_store.h; #1049, #1061): a well-formed store is
 * accepted with its count, a store whose header or any table entry is out of
 * bounds is refused whole, and the roots are read from the checked copy of
 * the table. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_shuffle.h"
#include "tls_ca_store.h"

#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);                          \
            abort();                                                                               \
        }                                                                                          \
    } while (0)

/* Two roots, 3 and 2 bytes, after a two-entry table. */
static uint32_t make_store(uint8_t* out) {
    const uint32_t table = (uint32_t)sizeof(wasmos_keyring_ca_store_t);
    const uint32_t der = table + 2u * (uint32_t)sizeof(wasmos_keyring_ca_root_t);
    wasmos_keyring_ca_store_t header = {.version = WASMOS_KEYRING_CA_STORE_VERSION,
                                        .generation = 1u,
                                        .count = 2u,
                                        .size = der + 5u};
    wasmos_keyring_ca_root_t roots[2] = {{.offset = der, .length = 3u},
                                         {.offset = der + 3u, .length = 2u}};
    memcpy(out, &header, sizeof(header));
    memcpy(out + table, roots, sizeof(roots));
    memcpy(out + der, "\x01\x02\x03\x04\x05", 5u);
    return der + 5u;
}

/* What the trust load does: copy the header and the table once, check the
 * copies. Returns the count or NO_TRUST; `out` receives the table. */
static int32_t check(const uint8_t* store, uint32_t written, wasmos_keyring_ca_root_t* out) {
    wasmos_keyring_ca_store_t header;
    const int32_t count = tls_ca_store_header(store, written, &header);
    if (count < 0) {
        return count;
    }
    memcpy(out, store + sizeof(header), (size_t)count * sizeof(*out));
    const int32_t rc = tls_ca_store_check_table(out, (uint32_t)count, written);
    return rc != 0 ? rc : count;
}

static void set_root(uint8_t* store, uint32_t i, uint32_t offset, uint32_t length) {
    wasmos_keyring_ca_root_t root = {.offset = offset, .length = length};
    memcpy(store + sizeof(wasmos_keyring_ca_store_t) + i * sizeof(root), &root, sizeof(root));
}

static void set_header(uint8_t* store, uint32_t version, uint32_t count, uint32_t size) {
    wasmos_keyring_ca_store_t header = {
        .version = version, .generation = 1u, .count = count, .size = size};
    memcpy(store, &header, sizeof(header));
}

static void test_a_well_formed_store_is_accepted(void) {
    uint8_t store[64];
    wasmos_keyring_ca_root_t roots[8];
    const uint32_t len = make_store(store);
    CHECK(check(store, len, roots) == 2, "two roots");
    CHECK(roots[1].length == 2u && store[roots[1].offset] == 4u,
          "the second root is where it says");
}

static void test_a_short_or_foreign_header_is_refused(void) {
    uint8_t store[64];
    wasmos_keyring_ca_root_t roots[8];
    uint32_t len = make_store(store);
    CHECK(check(NULL, len, roots) == WASMOS_ERR_TLS_NO_TRUST, "no store");
    CHECK(check(store, 15u, roots) == WASMOS_ERR_TLS_NO_TRUST, "shorter than a header");
    CHECK(check(store, len - 1u, roots) == WASMOS_ERR_TLS_NO_TRUST,
          "a size other than what was written");
    set_header(store, WASMOS_KEYRING_CA_STORE_VERSION + 1u, 2u, len);
    CHECK(check(store, len, roots) == WASMOS_ERR_TLS_NO_TRUST, "another version");
    set_header(store, WASMOS_KEYRING_CA_STORE_VERSION, 0u, len);
    CHECK(check(store, len, roots) == WASMOS_ERR_TLS_NO_TRUST, "no root");
    set_header(store, WASMOS_KEYRING_CA_STORE_VERSION, 0x20000000u, len);
    CHECK(check(store, len, roots) == WASMOS_ERR_TLS_NO_TRUST, "a table larger than the store");
}

static void test_an_entry_out_of_bounds_refuses_the_store(void) {
    uint8_t store[64];
    wasmos_keyring_ca_root_t roots[8];
    const uint32_t len = make_store(store);
    const uint32_t der = len - 5u;
    set_root(store, 1u, der + 3u, 3u);
    CHECK(check(store, len, roots) == WASMOS_ERR_TLS_NO_TRUST, "a root past the end");
    set_root(store, 1u, len + 1u, 0x7fffffffu);
    CHECK(check(store, len, roots) == WASMOS_ERR_TLS_NO_TRUST, "an offset past the end");
    set_root(store, 1u, 0xfffffff0u, 0x20u);
    CHECK(check(store, len, roots) == WASMOS_ERR_TLS_NO_TRUST, "a sum that wraps");
    set_root(store, 1u, 4u, 2u);
    CHECK(check(store, len, roots) == WASMOS_ERR_TLS_NO_TRUST, "a root over the header and table");
    set_root(store, 1u, der + 3u, 0u);
    CHECK(check(store, len, roots) == WASMOS_ERR_TLS_NO_TRUST, "an empty root");
    set_root(store, 1u, der + 3u, 2u);
    CHECK(check(store, len, roots) == 2, "and restored, it is accepted again");
}

int main(void) {
    static const wasmos_test_void_case_t cases[] = {
        WASMOS_TEST_CASE(test_a_well_formed_store_is_accepted),
        WASMOS_TEST_CASE(test_a_short_or_foreign_header_is_refused),
        WASMOS_TEST_CASE(test_an_entry_out_of_bounds_refuses_the_store),
    };
    (void)wasmos_test_run_all_void(cases, (int)(sizeof(cases) / sizeof(cases[0])));
    printf("test_libtls_ca_store: ok\n");
    return 0;
}
