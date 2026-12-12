/* Host unit test for the workbench's app catalog
 * (src/services/workbench/app_catalog.c).
 *
 * The catalog turns a package's asset table into start-menu entries: one per
 * launcher, named and grouped by the launcher's own keys or the app's, with the
 * icon asset copied out. These cases build asset tables the way the packer
 * does (wasmos_wap_format.h records around a deterministic CBOR manifest) and
 * check the entries, the fallbacks, the refusals, the order and the lookup. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cbor.h"
#include "test_shuffle.h"

#include "app_catalog.h"
#include "wasmos/wap_meta.h"

static int g_failures;
static int g_checks;

static void expect(int cond, const char* what) {
    g_checks++;
    if (!cond) {
        g_failures++;
        printf("[fail] %s\n", what);
    }
}

/* ---- building packages ------------------------------------------------------- */

typedef struct {
    uint8_t bytes[4096];
    uint32_t size;
    uint32_t count;
} table_t;

static void table_add(table_t* t, uint16_t format, const char* name, const void* data,
                      uint32_t size) {
    const uint16_t nlen = (uint16_t)strlen(name);
    memcpy(t->bytes + t->size, &format, 2);
    memcpy(t->bytes + t->size + 2, &nlen, 2);
    memcpy(t->bytes + t->size + 4, &size, 4);
    memcpy(t->bytes + t->size + 8, name, nlen);
    memcpy(t->bytes + t->size + 8 + nlen, data, size);
    t->size += 8u + nlen + size;
    t->count++;
}

typedef struct {
    const char* name;     /* NULL: no key */
    const char* category; /* NULL: no key */
    const char* icon;     /* NULL: no key */
    const char* args[3];  /* NULL-terminated */
} launcher_t;

/* A manifest with `display_name` and the optional app keys, then the
 * launchers, in deterministic key order (shorter keys first, then bytewise). */
static uint32_t manifest(uint8_t* out, uint32_t cap, const char* display_name, const char* category,
                         const char* icon, const launcher_t* launchers, int n) {
    CborEncoder enc, map, arr, lmap, args;
    cbor_encoder_init(&enc, out, cap, 0);
    const size_t keys = 1 + (category != NULL) + (icon != NULL) + (n >= 0);
    cbor_encoder_create_map(&enc, &map, keys);
    if (icon) {
        cbor_encode_text_stringz(&map, "icon");
        cbor_encode_text_stringz(&map, icon);
    }
    if (category) {
        cbor_encode_text_stringz(&map, "category");
        cbor_encode_text_stringz(&map, category);
    }
    if (n >= 0) {
        cbor_encode_text_stringz(&map, "launchers");
        cbor_encoder_create_array(&map, &arr, (size_t)n);
        for (int i = 0; i < n; ++i) {
            const launcher_t* l = &launchers[i];
            size_t nargs = 0;
            while (nargs < 3 && l->args[nargs])
                nargs++;
            cbor_encoder_create_map(
                &arr, &lmap, 1 + (l->icon != NULL) + (l->name != NULL) + (l->category != NULL));
            cbor_encode_text_stringz(&lmap, "args");
            cbor_encoder_create_array(&lmap, &args, nargs);
            for (size_t a = 0; a < nargs; ++a)
                cbor_encode_text_stringz(&args, l->args[a]);
            cbor_encoder_close_container(&lmap, &args);
            if (l->icon) {
                cbor_encode_text_stringz(&lmap, "icon");
                cbor_encode_text_stringz(&lmap, l->icon);
            }
            if (l->name) {
                cbor_encode_text_stringz(&lmap, "name");
                cbor_encode_text_stringz(&lmap, l->name);
            }
            if (l->category) {
                cbor_encode_text_stringz(&lmap, "category");
                cbor_encode_text_stringz(&lmap, l->category);
            }
            cbor_encoder_close_container(&arr, &lmap);
        }
        cbor_encoder_close_container(&map, &arr);
    }
    cbor_encode_text_stringz(&map, "display_name");
    cbor_encode_text_stringz(&map, display_name);
    cbor_encoder_close_container(&enc, &map);
    return (uint32_t)cbor_encoder_get_buffer_size(&enc, out);
}

static const char ICON_A[] = "<svg a/>";
static const char ICON_B[] = "<svg b/>";

/* An app "Editor" in "Utilities" with icon a.svg; its two launchers are the
 * plain one and "New Window" (args --new --big) in "Tools" with icon b.svg. */
static void editor_table(table_t* t) {
    uint8_t m[1024];
    const launcher_t l[2] = {
        {NULL, NULL, NULL, {NULL}},
        {"New Window", "Tools", "b.svg", {"--new", "--big", NULL}},
    };
    memset(t, 0, sizeof(*t));
    const uint32_t n = manifest(m, sizeof(m), "Editor", "Utilities", "a.svg", l, 2);
    table_add(t, WASMOS_APP_ASSET_FORMAT_CBOR, WASMOS_APP_MANIFEST_ASSET, m, n);
    table_add(t, WASMOS_APP_ASSET_FORMAT_SVG, "a.svg", ICON_A, sizeof(ICON_A) - 1);
    table_add(t, WASMOS_APP_ASSET_FORMAT_SVG, "b.svg", ICON_B, sizeof(ICON_B) - 1);
}

/* ---- cases --------------------------------------------------------------------- */

static void test_each_launcher_is_an_entry(void) {
    app_catalog_t c = {0};
    table_t t;
    editor_table(&t);
    expect(app_catalog_add_package(&c, "/boot/apps/editor.wap", t.bytes, t.size, t.count) ==
               WASMOS_ERR_NONE,
           "a package with two launchers is added");
    expect(c.count == 2, "as two entries");
    const app_entry_t* plain = &c.items[0];
    expect(strcmp(plain->name, "Editor") == 0 && strcmp(plain->category, "Utilities") == 0,
           "a launcher without name or category takes the app's");
    expect(strcmp(plain->path, "/boot/apps/editor.wap") == 0 && plain->args_len == 0,
           "its path is the package's and it has no arguments");
    expect(plain->icon_size == sizeof(ICON_A) - 1 &&
               memcmp(plain->icon, ICON_A, plain->icon_size) == 0 &&
               plain->icon_format == WASMOS_APP_ASSET_FORMAT_SVG,
           "and the app's icon asset, copied");
    const app_entry_t* extra = &c.items[1];
    expect(strcmp(extra->name, "New Window") == 0 && strcmp(extra->category, "Tools") == 0,
           "a launcher's own name and category win");
    expect(extra->args_len == 12 && memcmp(extra->args, "--new\0--big\0", 12) == 0,
           "its arguments are a spawn argument list, each followed by a NUL");
    expect(extra->icon_size == sizeof(ICON_B) - 1 && memcmp(extra->icon, ICON_B, 8) == 0,
           "and its own icon wins");
    memset(t.bytes, 0, sizeof(t.bytes));
    expect(strcmp(extra->name, "New Window") == 0 && extra->icon[0] == '<',
           "entries do not point into the table");
    app_catalog_clear(&c);
    expect(c.count == 0 && c.items == NULL, "clearing empties the catalog");
}

static void test_packages_that_are_not_listed(void) {
    app_catalog_t c = {0};
    table_t t;
    uint8_t m[256];
    expect(app_catalog_add_package(&c, "/x.wap", NULL, 0, 0) == WASMOS_ERR_NONE && c.count == 0,
           "a package without assets adds nothing");
    memset(&t, 0, sizeof(t));
    const uint32_t n = manifest(m, sizeof(m), "Quiet", NULL, NULL, NULL, -1);
    table_add(&t, WASMOS_APP_ASSET_FORMAT_CBOR, WASMOS_APP_MANIFEST_ASSET, m, n);
    expect(app_catalog_add_package(&c, "/q.wap", t.bytes, t.size, t.count) == WASMOS_ERR_NONE &&
               c.count == 0,
           "a manifest without launchers adds nothing");
    app_catalog_clear(&c);
}

static void test_fallbacks(void) {
    app_catalog_t c = {0};
    table_t t;
    uint8_t m[256];
    const launcher_t l[1] = {{NULL, NULL, "missing.svg", {NULL}}};
    memset(&t, 0, sizeof(t));
    const uint32_t n = manifest(m, sizeof(m), "Bare", NULL, NULL, l, 1);
    table_add(&t, WASMOS_APP_ASSET_FORMAT_CBOR, WASMOS_APP_MANIFEST_ASSET, m, n);
    expect(app_catalog_add_package(&c, "/b.wap", t.bytes, t.size, t.count) == WASMOS_ERR_NONE &&
               c.count == 1,
           "an app with one launcher is added");
    expect(strcmp(c.items[0].category, "Other") == 0, "an app without a category is in Other");
    expect(c.items[0].icon == NULL && c.items[0].icon_size == 0,
           "an icon the package does not carry is no icon");
    app_catalog_clear(&c);
}

static void test_a_broken_package_adds_nothing(void) {
    app_catalog_t c = {0};
    table_t t;
    editor_table(&t);
    expect(app_catalog_add_package(&c, "/e.wap", t.bytes, t.size, t.count) == WASMOS_ERR_NONE,
           "a first package is added");
    const uint32_t before = c.count;
    expect(app_catalog_add_package(&c, "/bad.wap", t.bytes, t.size, t.count + 1) < 0,
           "a table whose count overruns it is refused");
    t.bytes[8 + strlen(WASMOS_APP_MANIFEST_ASSET)] = 0xFF; /* the manifest's first byte */
    expect(app_catalog_add_package(&c, "/bad.wap", t.bytes, t.size, t.count) < 0,
           "a manifest that is not valid CBOR is refused");
    expect(c.count == before, "and neither adds an entry");
    app_catalog_clear(&c);
}

static void test_sorted_by_category_then_name(void) {
    app_catalog_t c = {0};
    table_t t;
    uint8_t m[256];
    const char* apps[][2] = {{"Zed", "Games"}, {"Calc", "Utilities"}, {"Ace", "Games"}};
    const launcher_t l[1] = {{NULL, NULL, NULL, {NULL}}};
    for (int i = 0; i < 3; ++i) {
        memset(&t, 0, sizeof(t));
        const uint32_t n = manifest(m, sizeof(m), apps[i][0], apps[i][1], NULL, l, 1);
        table_add(&t, WASMOS_APP_ASSET_FORMAT_CBOR, WASMOS_APP_MANIFEST_ASSET, m, n);
        (void)app_catalog_add_package(&c, "/p.wap", t.bytes, t.size, t.count);
    }
    app_catalog_sort(&c);
    expect(c.count == 3 && strcmp(c.items[0].name, "Ace") == 0 &&
               strcmp(c.items[1].name, "Zed") == 0 && strcmp(c.items[2].name, "Calc") == 0,
           "entries sort by category, then by name");
    expect(app_catalog_find(&c, "Calc") == &c.items[2], "an entry is found by name");
    expect(app_catalog_find(&c, "calc") == NULL, "names match exactly");
    app_catalog_clear(&c);
}

int main(void) {
    static const wasmos_test_void_case_t cases[] = {
        {"each launcher is an entry", test_each_launcher_is_an_entry},
        {"packages that are not listed", test_packages_that_are_not_listed},
        {"fallbacks", test_fallbacks},
        {"a broken package adds nothing", test_a_broken_package_adds_nothing},
        {"sorted by category then name", test_sorted_by_category_then_name},
    };
    const uint64_t seed = wasmos_test_run_all_void(cases, (int)(sizeof(cases) / sizeof(cases[0])));
    printf("test_workbench_catalog: %d checks, %d failures\n", g_checks, g_failures);
    if (g_failures) {
        wasmos_test_report_seed(seed);
    }
    return g_failures == 0 ? 0 : 1;
}
