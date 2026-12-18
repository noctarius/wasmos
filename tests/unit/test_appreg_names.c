/* Host unit test for the app registry's naming rule
 * (src/services/appreg/appreg_names.c): an entry of an unverified package
 * never shows under the name of a verified package's entry, ASCII case
 * ignored; it takes the package's file name, or its path when the file name
 * is such a name too. */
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
static app_catalog_t g_catalog;

static void reset(void) {
    for (uint32_t i = 0; i < g_catalog.count; ++i) {
        free(g_items[i].name);
        free(g_items[i].path);
    }
    memset(g_items, 0, sizeof(g_items));
    memset(&g_catalog, 0, sizeof(g_catalog));
    g_catalog.items = g_items;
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
    add("Media Player", "/boot/system/utils/player.wap", APP_TRUST_SYSTEM);
    app_entry_t* u = add("Media Player", "/boot/apps/fake.wap", APP_TRUST_UNSIGNED);
    appreg_naming_rule(&g_catalog);
    expect(strcmp(u->name, "fake") == 0 && renamed(u), "the unsigned one is its file name");
    expect(strcmp(g_items[0].name, "Media Player") == 0 && !renamed(&g_items[0]),
           "the verified one keeps its name");
}

static void test_case_does_not_hide_a_collision(void) {
    reset();
    add("Terminal", "/boot/system/utils/terminal.wap", APP_TRUST_SYSTEM);
    app_entry_t* u = add("TERMINAL", "/user/apps/shell.wap", APP_TRUST_ALLOWED);
    appreg_naming_rule(&g_catalog);
    expect(strcmp(u->name, "shell") == 0 && renamed(u), "a name differing in case is renamed");
}

static void test_a_file_name_that_collides_falls_back_to_the_path(void) {
    reset();
    add("Terminal", "/boot/system/utils/terminal.wap", APP_TRUST_PUBLISHER);
    app_entry_t* u = add("Terminal", "/user/apps/terminal.wap", APP_TRUST_INVALID);
    appreg_naming_rule(&g_catalog);
    expect(strcmp(u->name, "/user/apps/terminal.wap") == 0 && renamed(u),
           "a file name that is a verified name too gives way to the path");
}

static void test_only_collisions_with_verified_names_rename(void) {
    reset();
    add("Notes", "/user/apps/notes.wap", APP_TRUST_UNSIGNED);
    app_entry_t* u = add("Notes", "/user/apps/notes2.wap", APP_TRUST_UNSIGNED);
    add("Calculator", "/boot/apps/calculator.wap", APP_TRUST_PUBLISHER);
    app_entry_t* v = add("Calculator", "/boot/apps/calc2.wap", APP_TRUST_SYSTEM);
    appreg_naming_rule(&g_catalog);
    expect(strcmp(u->name, "Notes") == 0 && !renamed(u) && !renamed(&g_items[0]),
           "two unverified packages may share a name");
    expect(strcmp(v->name, "Calculator") == 0 && !renamed(v) && !renamed(&g_items[2]),
           "and so may two verified ones");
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
    };
    const uint64_t seed = wasmos_test_run_all_void(cases, (int)(sizeof(cases) / sizeof(cases[0])));
    reset();
    printf("test_appreg_names: %d checks, %d failures\n", g_checks, g_failures);
    if (g_failures)
        wasmos_test_report_seed(seed);
    return g_failures == 0 ? 0 : 1;
}
