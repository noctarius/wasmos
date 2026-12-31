/* Host unit test for the workbench's app catalog
 * (src/services/workbench/app_catalog.c).
 *
 * The catalog turns a package's asset table into start-menu entries: one per
 * launcher, named and grouped by the launcher's own keys or the app's, with the
 * icon asset copied out. These cases build asset tables the way the packer
 * does (wasmos_wap_format.h records around a deterministic CBOR manifest) and
 * check the entries, the fallbacks, the refusals, the order and the lookup;
 * and the document records (`documents`) and the openers of a file name; and
 * the app registry's LIST records (wasmos_appreg_entry_t) taken as entries. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cbor.h"
#include "test_shuffle.h"

#include "app_catalog.h"
#include "wasmos/wap_meta.h"
#include "wasmos_driver_abi.h"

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

typedef struct {
    const char* role;    /* NULL: no key */
    const char* exts[4]; /* NULL-terminated; exts[0] "!" makes `extensions` text, not an array */
} doc_t;

/* A manifest with `display_name`, the documents, and with `launcher` one
 * plain launcher, in deterministic key order. */
static uint32_t doc_manifest(uint8_t* out, uint32_t cap, const char* display_name,
                             const doc_t* docs, int n, int launcher) {
    CborEncoder enc, map, arr, dmap, exts, larr, lmap, args;
    cbor_encoder_init(&enc, out, cap, 0);
    cbor_encoder_create_map(&enc, &map, 2u + (launcher != 0));
    cbor_encode_text_stringz(&map, "documents");
    cbor_encoder_create_array(&map, &arr, (size_t)n);
    for (int i = 0; i < n; ++i) {
        const doc_t* d = &docs[i];
        cbor_encoder_create_map(&arr, &dmap, 2u + (d->role != NULL));
        cbor_encode_text_stringz(&dmap, "name");
        cbor_encode_text_stringz(&dmap, "Type");
        if (d->role) {
            cbor_encode_text_stringz(&dmap, "role");
            cbor_encode_text_stringz(&dmap, d->role);
        }
        cbor_encode_text_stringz(&dmap, "extensions");
        if (d->exts[0] && strcmp(d->exts[0], "!") == 0) {
            cbor_encode_text_stringz(&dmap, "txt");
        } else {
            size_t ne = 0;
            while (ne < 4 && d->exts[ne])
                ne++;
            cbor_encoder_create_array(&dmap, &exts, ne);
            for (size_t k = 0; k < ne; ++k)
                cbor_encode_text_stringz(&exts, d->exts[k]);
            cbor_encoder_close_container(&dmap, &exts);
        }
        cbor_encoder_close_container(&arr, &dmap);
    }
    cbor_encoder_close_container(&map, &arr);
    if (launcher) {
        cbor_encode_text_stringz(&map, "launchers");
        cbor_encoder_create_array(&map, &larr, 1);
        cbor_encoder_create_map(&larr, &lmap, 1);
        cbor_encode_text_stringz(&lmap, "args");
        cbor_encoder_create_array(&lmap, &args, 0);
        cbor_encoder_close_container(&lmap, &args);
        cbor_encoder_close_container(&larr, &lmap);
        cbor_encoder_close_container(&map, &larr);
    }
    cbor_encode_text_stringz(&map, "display_name");
    cbor_encode_text_stringz(&map, display_name);
    cbor_encoder_close_container(&enc, &map);
    return (uint32_t)cbor_encoder_get_buffer_size(&enc, out);
}

static int32_t add_doc_package(app_catalog_t* c, const char* path, const char* display_name,
                               const doc_t* docs, int n, int launcher) {
    table_t t;
    uint8_t m[1024];
    memset(&t, 0, sizeof(t));
    const uint32_t len = doc_manifest(m, sizeof(m), display_name, docs, n, launcher);
    table_add(&t, WASMOS_APP_ASSET_FORMAT_CBOR, WASMOS_APP_MANIFEST_ASSET, m, len);
    return app_catalog_add_package(c, path, t.bytes, t.size, t.count);
}

/* ---- cases --------------------------------------------------------------------- */

static void test_each_launcher_is_an_entry(void) {
    app_catalog_t c = {0};
    table_t t;
    editor_table(&t);
    expect(app_catalog_add_package(&c, "/wasmos/apps/editor.wap", t.bytes, t.size, t.count) ==
               WASMOS_ERR_NONE,
           "a package with two launchers is added");
    expect(c.count == 2, "as two entries");
    const app_entry_t* plain = &c.items[0];
    expect(strcmp(plain->name, "Editor") == 0 && strcmp(plain->category, "Utilities") == 0,
           "a launcher without name or category takes the app's");
    expect(strcmp(plain->path, "/wasmos/apps/editor.wap") == 0 && plain->args_len == 0,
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

static void test_documents_of_a_package_without_launchers(void) {
    app_catalog_t c = {0};
    const doc_t docs[1] = {{"viewer", {"wav", "OGG", NULL}}};
    const app_doc_t* out[4];
    expect(add_doc_package(&c, "/wasmos/apps/player.wap", "Player", docs, 1, 0) == WASMOS_ERR_NONE,
           "a package with documents and no launchers is accepted");
    expect(c.count == 0, "and has no menu entry");
    expect(c.doc_count == 2, "but a record per extension");
    app_catalog_sort(&c);
    expect(app_catalog_openers(&c, "/user/music/song.ogg", out, 4) == 1 &&
               strcmp(out[0]->path, "/wasmos/apps/player.wap") == 0 &&
               strcmp(out[0]->app, "Player") == 0 && out[0]->role == APP_DOC_VIEWER,
           "a file of a claimed extension has the package as its opener");
    expect(app_catalog_openers(&c, "SONG.WAV", out, 4) == 1, "extensions match whatever the case");
    expect(app_catalog_openers(&c, "/user/notes.txt", out, 4) == 0, "an unclaimed one has none");
    app_catalog_clear(&c);
    expect(c.doc_count == 0 && c.docs == NULL, "clearing drops the records");
}

static void test_openers_order(void) {
    app_catalog_t c = {0};
    const doc_t viewer[1] = {{"viewer", {"txt", NULL}}};
    const doc_t editor[1] = {{"editor", {"txt", NULL}}};
    const doc_t both[2] = {{"viewer", {"txt", NULL}}, {"editor", {"md", "TXT", NULL}}};
    const app_doc_t* out[8];
    expect(add_doc_package(&c, "/a/view.wap", "Viewer", viewer, 1, 1) == WASMOS_ERR_NONE &&
               add_doc_package(&c, "/a/zed.wap", "Zed", editor, 1, 1) == WASMOS_ERR_NONE &&
               add_doc_package(&c, "/a/both.wap", "Both", both, 2, 0) == WASMOS_ERR_NONE &&
               add_doc_package(&c, "/a/ace.wap", "Ace", editor, 1, 0) == WASMOS_ERR_NONE,
           "four packages claim .txt");
    app_catalog_sort(&c);
    const uint32_t n = app_catalog_openers(&c, "/home/readme.txt", out, 8);
    expect(n == 4, "each package opens it once, though Both claims it twice");
    expect(n == 4 && strcmp(out[0]->app, "Ace") == 0 && strcmp(out[1]->app, "Both") == 0 &&
               strcmp(out[2]->app, "Zed") == 0 && strcmp(out[3]->app, "Viewer") == 0,
           "editors first, by name, then viewers");
    expect(n == 4 && out[1]->role == APP_DOC_EDITOR,
           "a package claiming it as editor and viewer counts as its editor");
    expect(app_catalog_openers(&c, "x.txt", out, 1) == 4 && strcmp(out[0]->app, "Ace") == 0,
           "the count is all of them, however few are written");
    app_catalog_clear(&c);
}

static void test_names_without_an_extension(void) {
    app_catalog_t c = {0};
    const doc_t editor[1] = {{"editor", {"txt", "bashrc", NULL}}};
    const app_doc_t* out[2];
    expect(add_doc_package(&c, "/a/ed.wap", "Ed", editor, 1, 0) == WASMOS_ERR_NONE,
           "Ed claims two");
    app_catalog_sort(&c);
    expect(app_catalog_openers(&c, "/home/README", out, 2) == 0, "a name without a dot has none");
    expect(app_catalog_openers(&c, "/home/.bashrc", out, 2) == 0,
           "a name whose only dot leads it has none");
    expect(app_catalog_openers(&c, "/home/notes.d/txt", out, 2) == 0,
           "a dot in a directory is not the name's");
    expect(app_catalog_openers(&c, "/home/notes.", out, 2) == 0, "a trailing dot is no extension");
    app_catalog_clear(&c);
}

static void test_malformed_documents_are_left_out(void) {
    app_catalog_t c = {0};
    const doc_t docs[3] = {
        {"composer", {"txt", NULL}}, /* an unknown role */
        {NULL, {"md", NULL}},        /* no role */
        {"viewer", {"!", NULL}},     /* extensions is text */
    };
    expect(add_doc_package(&c, "/a/odd.wap", "Odd", docs, 3, 1) == WASMOS_ERR_NONE,
           "a package with malformed documents is still accepted");
    expect(c.count == 1 && c.doc_count == 0, "with its launcher and none of those documents");
    app_catalog_clear(&c);
}

/* ---- registry records ------------------------------------------------------- */

/* One LIST record into `out` the way the registry writes it: the header, the
 * strings and the icon, padded to 4 bytes. Returns its size. */
static uint32_t record(uint8_t* out, const char* name, const char* category, const char* path,
                       const char* args, uint32_t args_len, const void* icon, uint32_t icon_len,
                       uint8_t trust, uint8_t flags) {
    wasmos_appreg_entry_t h;
    memset(&h, 0, sizeof(h));
    h.trust = trust;
    h.flags = flags;
    h.icon_format = icon_len ? 2 : 0;
    h.cap_mask = 0x5;
    h.key_id[0] = 0xab;
    h.name_len = (uint16_t)strlen(name);
    h.category_len = (uint16_t)strlen(category);
    h.path_len = (uint16_t)strlen(path);
    h.args_len = (uint16_t)args_len;
    h.icon_len = icon_len;
    uint32_t at = sizeof(h);
    memcpy(out + at, name, h.name_len);
    at += h.name_len;
    memcpy(out + at, category, h.category_len);
    at += h.category_len;
    memcpy(out + at, path, h.path_len);
    at += h.path_len;
    memcpy(out + at, args, args_len);
    at += args_len;
    memcpy(out + at, icon, icon_len);
    at += icon_len;
    while (at & 3u)
        out[at++] = 0;
    h.bytes = at;
    memcpy(out, &h, sizeof(h));
    return at;
}

static void test_registry_records_are_entries(void) {
    app_catalog_t c = {0};
    uint8_t buf[512];
    static const uint8_t icon[5] = {1, 2, 3, 4, 5};
    uint32_t n = record(
        buf, "Notes", "Office", "/user/apps/notes.wap", "a\0b", 4, icon, 5, 0 /* UNSIGNED */, 0);
    n += record(buf + n, "Clock", "", "/wasmos/apps/clock.wap", "", 0, NULL, 0, 1 /* SYSTEM */, 0);
    uint32_t used = 0;
    expect(app_catalog_add_record(&c, buf, n, &used) == WASMOS_ERR_NONE,
           "the first record is read");
    const uint32_t first = used;
    expect(first > 0 && (first & 3u) == 0, "it says how many bytes it took");
    expect(app_catalog_add_record(&c, buf + first, n - first, &used) == WASMOS_ERR_NONE &&
               first + used == n,
           "the second follows it");
    const app_entry_t* e = app_catalog_find(&c, "Notes");
    expect(e && strcmp(e->category, "Office") == 0 && strcmp(e->path, "/user/apps/notes.wap") == 0,
           "the strings are copied");
    expect(e && e->args_len == 4 && memcmp(e->args, "a\0b", 4) == 0, "the argument list is kept");
    expect(e && e->icon_size == 5 && e->icon_format == 2 && memcmp(e->icon, icon, 5) == 0,
           "the icon is copied");
    expect(e && e->trust_known && e->trust == 0 && e->caps_known && e->cap_mask == 0x5 &&
               e->key_id[0] == 0xab,
           "the trust, key and capabilities are known");
    e = app_catalog_find(&c, "Clock");
    expect(e && e->trust == 1 && e->icon_size == 0 && e->args_len == 0, "a record without extras");
    app_catalog_clear(&c);
}

static void test_malformed_records_are_refused(void) {
    app_catalog_t c = {0};
    uint8_t buf[256];
    uint32_t used = 0;
    const uint32_t n = record(buf, "Notes", "", "/a.wap", "", 0, NULL, 0, 0, 0);
    expect(app_catalog_add_record(&c, buf, sizeof(wasmos_appreg_entry_t) - 1u, &used) ==
               WASMOS_INVAL,
           "a header cut short");
    expect(app_catalog_add_record(&c, buf, n - 4u, &used) == WASMOS_INVAL,
           "a record past what was written");
    wasmos_appreg_entry_t h;
    memcpy(&h, buf, sizeof(h));
    h.bytes = (uint32_t)sizeof(h) + 2u;
    memcpy(buf, &h, sizeof(h));
    expect(app_catalog_add_record(&c, buf, n, &used) == WASMOS_INVAL,
           "strings longer than the record");
    record(buf, "Notes", "", "/a.wap", "", 0, NULL, 0, 0, 0);
    memcpy(&h, buf, sizeof(h));
    h.icon_len = 0xfffffff0u;
    memcpy(buf, &h, sizeof(h));
    expect(app_catalog_add_record(&c, buf, n, &used) == WASMOS_INVAL, "an icon length that wraps");
    const uint32_t m = record(buf, "", "", "/a.wap", "", 0, NULL, 0, 0, 0);
    expect(app_catalog_add_record(&c, buf, m, &used) == WASMOS_INVAL, "no name");
    expect(c.count == 0, "nothing was added");
    app_catalog_clear(&c);
}

int main(void) {
    static const wasmos_test_void_case_t cases[] = {
        {"each launcher is an entry", test_each_launcher_is_an_entry},
        {"packages that are not listed", test_packages_that_are_not_listed},
        {"fallbacks", test_fallbacks},
        {"a broken package adds nothing", test_a_broken_package_adds_nothing},
        {"sorted by category then name", test_sorted_by_category_then_name},
        {"documents of a package without launchers", test_documents_of_a_package_without_launchers},
        {"openers order", test_openers_order},
        {"names without an extension", test_names_without_an_extension},
        {"malformed documents are left out", test_malformed_documents_are_left_out},
        {"registry records are entries", test_registry_records_are_entries},
        {"malformed records are refused", test_malformed_records_are_refused},
    };
    const uint64_t seed = wasmos_test_run_all_void(cases, (int)(sizeof(cases) / sizeof(cases[0])));
    printf("test_workbench_catalog: %d checks, %d failures\n", g_checks, g_failures);
    if (g_failures) {
        wasmos_test_report_seed(seed);
    }
    return g_failures == 0 ? 0 : 1;
}
