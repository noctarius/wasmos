/* Host unit test for the app registry's naming rule
 * (src/services/appreg/appreg_names.c): an entry of an unverified package
 * never shows under the name of a verified package's entry or document
 * record, ASCII case ignored; it takes the package's file name, or its path
 * when the file name is such a name too. Nor does it show with a verified
 * package's icon. The same rule holds for one package described apart from
 * the listing (appreg_naming_rule_entry, APPREG_IPC_DESCRIBE_REQ). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "appreg_names.h"
#include "test_shuffle.h"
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

static char* dup_s(const char* s) {
    char* out = (char*)malloc(strlen(s) + 1);
    strcpy(out, s);
    return out;
}

static app_entry_t g_items[8];
static app_doc_t g_docs[8];
static app_catalog_t g_catalog;

static void reset(void) {
    for (uint32_t i = 0; i < g_catalog.count; ++i) {
        free(g_items[i].name);
        free(g_items[i].path);
        free(g_items[i].icon);
    }
    for (uint32_t i = 0; i < g_catalog.doc_count; ++i) {
        free(g_docs[i].app);
        free(g_docs[i].path);
    }
    memset(g_items, 0, sizeof(g_items));
    memset(g_docs, 0, sizeof(g_docs));
    memset(&g_catalog, 0, sizeof(g_catalog));
    g_catalog.items = g_items;
    g_catalog.docs = g_docs;
}

static void set_icon(app_entry_t* e, const char* bytes) {
    e->icon_size = (uint32_t)strlen(bytes);
    e->icon = (uint8_t*)malloc(e->icon_size);
    memcpy(e->icon, bytes, e->icon_size);
    e->icon_format = 3;
}

static app_doc_t* add_doc(const char* app, const char* path, uint8_t trust) {
    app_doc_t* d = &g_docs[g_catalog.doc_count++];
    d->app = dup_s(app);
    d->path = dup_s(path);
    d->trust = trust;
    return d;
}

static int withheld(const app_entry_t* e) {
    return (e->trust_flags & WASMOS_APPREG_ENTRY_ICON_WITHHELD) != 0;
}

static app_entry_t* add(const char* name, const char* path, uint8_t trust) {
    app_entry_t* e = &g_items[g_catalog.count++];
    e->name = dup_s(name);
    e->path = dup_s(path);
    e->trust = trust;
    return e;
}

static int renamed(const app_entry_t* e) {
    return (e->trust_flags & WASMOS_APPREG_ENTRY_RENAMED) != 0;
}

static void test_an_unverified_package_takes_its_file_name(void) {
    reset();
    add("Media Player", "/wasmos/system/utils/player.wap", APP_TRUST_SYSTEM);
    app_entry_t* u = add("Media Player", "/wasmos/apps/fake.wap", APP_TRUST_UNSIGNED);
    appreg_naming_rule(&g_catalog);
    expect(strcmp(u->name, "fake") == 0 && renamed(u), "the unsigned one is its file name");
    expect(strcmp(g_items[0].name, "Media Player") == 0 && !renamed(&g_items[0]),
           "the verified one keeps its name");
}

static void test_case_does_not_hide_a_collision(void) {
    reset();
    add("Terminal", "/wasmos/system/utils/terminal.wap", APP_TRUST_SYSTEM);
    app_entry_t* u = add("TERMINAL", "/user/apps/shell.wap", APP_TRUST_ALLOWED);
    appreg_naming_rule(&g_catalog);
    expect(strcmp(u->name, "shell") == 0 && renamed(u), "a name differing in case is renamed");
}

static void test_a_file_name_that_collides_falls_back_to_the_path(void) {
    reset();
    add("Terminal", "/wasmos/system/utils/terminal.wap", APP_TRUST_PUBLISHER);
    app_entry_t* u = add("Terminal", "/user/apps/terminal.wap", APP_TRUST_INVALID);
    appreg_naming_rule(&g_catalog);
    expect(strcmp(u->name, "/user/apps/terminal.wap") == 0 && renamed(u),
           "a file name that is a verified name too gives way to the path");
}

static void test_only_collisions_with_verified_names_rename(void) {
    reset();
    add("Notes", "/user/apps/notes.wap", APP_TRUST_UNSIGNED);
    app_entry_t* u = add("Notes", "/user/apps/notes2.wap", APP_TRUST_UNSIGNED);
    add("Calculator", "/wasmos/apps/calculator.wap", APP_TRUST_PUBLISHER);
    app_entry_t* v = add("Calculator", "/wasmos/apps/calc2.wap", APP_TRUST_SYSTEM);
    appreg_naming_rule(&g_catalog);
    expect(strcmp(u->name, "Notes") == 0 && !renamed(u) && !renamed(&g_items[0]),
           "two unverified packages may share a name");
    expect(strcmp(v->name, "Calculator") == 0 && !renamed(v) && !renamed(&g_items[2]),
           "and so may two verified ones");
}

static void test_a_renamed_entry_loses_its_icon(void) {
    reset();
    app_entry_t* v = add("Media Player", "/wasmos/system/utils/player.wap", APP_TRUST_SYSTEM);
    set_icon(v, "player icon");
    app_entry_t* u = add("Media Player", "/user/apps/fake.wap", APP_TRUST_UNSIGNED);
    set_icon(u, "another icon");
    appreg_naming_rule(&g_catalog);
    expect(!u->icon && u->icon_size == 0 && u->icon_format == 0 && withheld(u),
           "the renamed entry's icon is withheld");
    expect(v->icon && !withheld(v), "the verified entry keeps its icon");
}

static void test_a_verified_app_s_icon_is_withheld_under_any_name(void) {
    reset();
    set_icon(add("Files", "/wasmos/apps/explorer.wap", APP_TRUST_PUBLISHER), "folder icon");
    app_entry_t* copy = add("Totally Files", "/user/apps/f.wap", APP_TRUST_ALLOWED);
    set_icon(copy, "folder icon");
    app_entry_t* own = add("Notes", "/user/apps/notes.wap", APP_TRUST_UNSIGNED);
    set_icon(own, "notes icon");
    appreg_naming_rule(&g_catalog);
    expect(!copy->icon && withheld(copy) && !renamed(copy),
           "a byte-for-byte copy of a verified icon is withheld, the name kept");
    expect(own->icon && !withheld(own), "an icon of its own stays");
}

static void test_document_records_follow_the_rule(void) {
    reset();
    add_doc("Text Editor", "/wasmos/apps/edit.wap", APP_TRUST_SYSTEM);
    app_doc_t* u = add_doc("text editor", "/user/apps/edit2.wap", APP_TRUST_UNSIGNED);
    app_entry_t* l = add("Text Editor", "/user/apps/other.wap", APP_TRUST_UNSIGNED);
    app_doc_t* own = add_doc("Hex View", "/user/apps/hex.wap", APP_TRUST_UNSIGNED);
    appreg_naming_rule(&g_catalog);
    expect(strcmp(u->app, "edit2") == 0 && (u->trust_flags & WASMOS_APPREG_ENTRY_RENAMED),
           "an unverified opener takes its file name");
    expect(strcmp(l->name, "other") == 0 && renamed(l),
           "a verified opener's app name is a verified name for launchers too");
    expect(strcmp(own->app, "Hex View") == 0 && own->trust_flags == 0,
           "an opener with a name of its own keeps it");
    expect(strcmp(g_docs[0].app, "Text Editor") == 0 && g_docs[0].trust_flags == 0,
           "the verified opener keeps its name");
}

static void test_an_icon_past_the_cap_is_not_served(void) {
    reset();
    app_entry_t* big = add("Big", "/user/apps/big.wap", APP_TRUST_PUBLISHER);
    set_icon(big, "0123456789");
    app_entry_t* small = add("Small", "/user/apps/small.wap", APP_TRUST_UNSIGNED);
    set_icon(small, "012345678");
    appreg_icon_cap(&g_catalog, 9);
    expect(!big->icon && big->icon_size == 0 && big->icon_format == 0 &&
               (big->trust_flags & WASMOS_APPREG_ENTRY_ICON_TOO_LARGE),
           "an icon past the cap is freed and marked");
    expect(small->icon && small->icon_size == 9 && small->trust_flags == 0,
           "an icon at the cap stays");
}

/* A described package, not in the listing, against the listing's verified
 * names and icons. */
static void test_a_described_package_follows_the_rule(void) {
    reset();
    set_icon(add("Media Player", "/boot/utils/player.wap", APP_TRUST_SYSTEM), "PLAYER");
    add_doc("Notes", "/wasmos/apps/notes.wap", APP_TRUST_PUBLISHER);
    app_entry_t e = {0};
    e.name = dup_s("media player");
    e.path = dup_s("/user/Downloads/claim.wap");
    e.trust = APP_TRUST_UNSIGNED;
    set_icon(&e, "OWN");
    appreg_naming_rule_entry(&g_catalog, &e);
    expect(strcmp(e.name, "claim") == 0 && renamed(&e), "a verified name gives way to the file");
    expect(!e.icon && withheld(&e), "and the icon goes with it");
    expect(strcmp(g_items[0].name, "Media Player") == 0, "the listing is not changed");
    free(e.name);
    free(e.path);
    memset(&e, 0, sizeof(e));
    e.name = dup_s("Copycat");
    e.path = dup_s("/user/copycat.wap");
    e.trust = APP_TRUST_ALLOWED;
    set_icon(&e, "PLAYER");
    appreg_naming_rule_entry(&g_catalog, &e);
    expect(strcmp(e.name, "Copycat") == 0 && !renamed(&e), "a name of its own stays");
    expect(!e.icon && withheld(&e), "a verified app's icon is withheld");
    free(e.name);
    free(e.path);
    memset(&e, 0, sizeof(e));
    e.name = dup_s("notes");
    e.path = dup_s("/user/notes2.wap");
    e.trust = APP_TRUST_INVALID;
    appreg_naming_rule_entry(&g_catalog, &e);
    expect(strcmp(e.name, "notes2") == 0 && renamed(&e), "a document app's name counts too");
    free(e.name);
    free(e.path);
    memset(&e, 0, sizeof(e));
    e.name = dup_s("Media Player");
    e.path = dup_s("/user/signed.wap");
    e.trust = APP_TRUST_PUBLISHER;
    set_icon(&e, "PLAYER");
    appreg_naming_rule_entry(&g_catalog, &e);
    expect(strcmp(e.name, "Media Player") == 0 && e.icon && e.trust_flags == 0,
           "a verified package is left as it is");
    free(e.name);
    free(e.path);
    free(e.icon);
    reset();
}

int main(void) {
    static const wasmos_test_void_case_t cases[] = {
        {"an unverified package takes its file name",
         test_an_unverified_package_takes_its_file_name},
        {"case does not hide a collision", test_case_does_not_hide_a_collision},
        {"a file name that collides falls back to the path",
         test_a_file_name_that_collides_falls_back_to_the_path},
        {"only collisions with verified names rename",
         test_only_collisions_with_verified_names_rename},
        {"a renamed entry loses its icon", test_a_renamed_entry_loses_its_icon},
        {"a verified app's icon is withheld under any name",
         test_a_verified_app_s_icon_is_withheld_under_any_name},
        {"document records follow the rule", test_document_records_follow_the_rule},
        {"an icon past the cap is not served", test_an_icon_past_the_cap_is_not_served},
        {"a described package follows the rule", test_a_described_package_follows_the_rule},
    };
    const uint64_t seed = wasmos_test_run_all_void(cases, (int)(sizeof(cases) / sizeof(cases[0])));
    reset();
    printf("test_appreg_names: %d checks, %d failures\n", g_checks, g_failures);
    if (g_failures)
        wasmos_test_report_seed(seed);
    return g_failures == 0 ? 0 : 1;
}
