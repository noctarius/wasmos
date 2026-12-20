/* Host unit test for wasm_imports_find_unknown (src/kernel/wasm_imports.c), the
 * import-section walk spawn admission uses to refuse a package that imports a
 * host call its runtime does not provide, for wasmos_app_check_imports
 * (src/kernel/wasmos_app.c), the admission check built on it, and for
 * wasmos_app_check_link_set, its counterpart over a dylink.0 link set, run
 * against the modules in tests/unit/fixtures/dylink (the only argument).
 *
 * Regression: 2026-12-06-unknown-hostcall-starts -- a package importing a host
 * call the kernel does not provide was admitted and started: both runtimes left
 * the import unlinked, the guest ran until it reached the call and trapped, and
 * the spawner saw only a process that died with a bare -1.
 *
 * Modules are built byte by byte from the WebAssembly core spec's binary format
 * (5.5). The stub runtime (stubs_app_runtime.c) provides wasmos.proc_exit and
 * wasmos.console_write only. Each case returns 0 to pass or __LINE__ to fail
 * (test_shuffle.h). */

#include "wasm_imports.h"
#include "wasm_driver.h"
#include "wasmos_app.h"

#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "test_shuffle.h"

static uint8_t g_mod[512];
static uint32_t g_len;

static void mod_begin(void) {
    static const uint8_t header[8] = {0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00};
    memcpy(g_mod, header, sizeof(header));
    g_len = sizeof(header);
}

static void put(const void* bytes, uint32_t len) {
    memcpy(&g_mod[g_len], bytes, len);
    g_len += len;
}

static void put_byte(uint8_t b) {
    g_mod[g_len++] = b;
}

/* An import section body under construction: entries are appended to g_sec and
 * mod_import_section() wraps them with their count. */
static uint8_t g_sec[256];
static uint32_t g_sec_len;
static uint32_t g_sec_count;

static void sec_begin(void) {
    g_sec_len = 0;
    g_sec_count = 0;
}

static void sec_name(const char* s) {
    uint32_t n = (uint32_t)strlen(s);
    g_sec[g_sec_len++] = (uint8_t)n;
    memcpy(&g_sec[g_sec_len], s, n);
    g_sec_len += n;
}

static void sec_func(const char* module, const char* name) {
    sec_name(module);
    sec_name(name);
    g_sec[g_sec_len++] = 0x00; /* func */
    g_sec[g_sec_len++] = 0x00; /* type index 0 */
    ++g_sec_count;
}

static void sec_memory(const char* module, const char* name) {
    sec_name(module);
    sec_name(name);
    g_sec[g_sec_len++] = 0x02; /* memory */
    g_sec[g_sec_len++] = 0x01; /* limits with a maximum */
    g_sec[g_sec_len++] = 0x01;
    g_sec[g_sec_len++] = 0x10;
    ++g_sec_count;
}

static void sec_table_and_global(void) {
    sec_name("env");
    sec_name("table");
    g_sec[g_sec_len++] = 0x01; /* table */
    g_sec[g_sec_len++] = 0x70; /* funcref */
    g_sec[g_sec_len++] = 0x00; /* limits, no maximum */
    g_sec[g_sec_len++] = 0x02;
    sec_name("env");
    sec_name("sp");
    g_sec[g_sec_len++] = 0x03; /* global */
    g_sec[g_sec_len++] = 0x7F; /* i32 */
    g_sec[g_sec_len++] = 0x01; /* mutable */
    g_sec_count += 2;
}

static void mod_import_section(void) {
    put_byte(0x02);
    put_byte((uint8_t)(g_sec_len + 1u));
    put_byte((uint8_t)g_sec_count);
    put(g_sec, g_sec_len);
}

/* A type section with one () -> () type, so the import section is not first. */
static void mod_type_section(void) {
    static const uint8_t type_sec[] = {0x01, 0x04, 0x01, 0x60, 0x00, 0x00};
    put(type_sec, sizeof(type_sec));
}

static int stub_known(const uint8_t* module, uint32_t module_len, const uint8_t* name,
                      uint32_t name_len) {
    return wasm_driver_import_known(module, module_len, name, name_len);
}

static int ref_is(const wasm_import_ref_t* ref, const char* module, const char* name) {
    return ref->module_len == strlen(module) && memcmp(ref->module, module, ref->module_len) == 0 &&
           ref->name_len == strlen(name) && memcmp(ref->name, name, ref->name_len) == 0;
}

static int test_a_module_without_imports_has_none_unknown(void) {
    mod_begin();
    mod_type_section();
    wasm_import_ref_t ref;
    return wasm_imports_find_unknown(g_mod, g_len, stub_known, &ref) == WASM_IMPORTS_ALL_KNOWN
               ? 0
               : __LINE__;
}

static int test_known_function_imports_pass(void) {
    mod_begin();
    mod_type_section();
    sec_begin();
    sec_func("wasmos", "proc_exit");
    sec_func("wasmos", "console_write");
    mod_import_section();
    wasm_import_ref_t ref;
    return wasm_imports_find_unknown(g_mod, g_len, stub_known, &ref) == WASM_IMPORTS_ALL_KNOWN
               ? 0
               : __LINE__;
}

/* The first unknown function import is named, by module and field. */
static int test_the_first_unknown_function_import_is_named(void) {
    mod_begin();
    mod_type_section();
    sec_begin();
    sec_func("wasmos", "proc_exit");
    sec_func("wasmos", "no_such_hostcall");
    sec_func("other", "also_missing");
    mod_import_section();
    wasm_import_ref_t ref;
    if (wasm_imports_find_unknown(g_mod, g_len, stub_known, &ref) != WASM_IMPORTS_UNKNOWN) {
        return __LINE__;
    }
    return ref_is(&ref, "wasmos", "no_such_hostcall") ? 0 : __LINE__;
}

/* A name the stub knows under another module is still unknown. */
static int test_the_module_name_counts(void) {
    mod_begin();
    sec_begin();
    sec_func("env", "proc_exit");
    mod_import_section();
    wasm_import_ref_t ref;
    if (wasm_imports_find_unknown(g_mod, g_len, stub_known, &ref) != WASM_IMPORTS_UNKNOWN) {
        return __LINE__;
    }
    return ref_is(&ref, "env", "proc_exit") ? 0 : __LINE__;
}

/* Table, memory and global imports are not host calls; they are skipped, and
 * the function import after them is still checked. */
static int test_non_function_imports_are_skipped(void) {
    mod_begin();
    sec_begin();
    sec_memory("env", "memory");
    sec_table_and_global();
    sec_func("wasmos", "missing_after_others");
    mod_import_section();
    wasm_import_ref_t ref;
    if (wasm_imports_find_unknown(g_mod, g_len, stub_known, &ref) != WASM_IMPORTS_UNKNOWN) {
        return __LINE__;
    }
    return ref_is(&ref, "wasmos", "missing_after_others") ? 0 : __LINE__;
}

/* A module cut anywhere inside its import section is malformed, never read
 * past its end. */
static int test_a_truncated_import_section_is_malformed(void) {
    mod_begin();
    sec_begin();
    sec_func("wasmos", "proc_exit");
    sec_func("wasmos", "console_write");
    mod_import_section();
    wasm_import_ref_t ref;
    for (uint32_t cut = 8u; cut < g_len; ++cut) {
        int rc = wasm_imports_find_unknown(g_mod, cut, stub_known, &ref);
        if (cut == 8u ? rc != WASM_IMPORTS_ALL_KNOWN : rc != WASM_IMPORTS_MALFORMED) {
            return __LINE__;
        }
    }
    return 0;
}

static int test_bad_headers_lengths_and_kinds_are_malformed(void) {
    wasm_import_ref_t ref;
    mod_begin();
    g_mod[4] = 0x02; /* version 2 */
    if (wasm_imports_find_unknown(g_mod, g_len, stub_known, &ref) != WASM_IMPORTS_MALFORMED) {
        return __LINE__;
    }
    /* A section length LEB128 longer than five bytes. */
    mod_begin();
    static const uint8_t long_leb[] = {0x02, 0x80, 0x80, 0x80, 0x80, 0x80, 0x00};
    put(long_leb, sizeof(long_leb));
    if (wasm_imports_find_unknown(g_mod, g_len, stub_known, &ref) != WASM_IMPORTS_MALFORMED) {
        return __LINE__;
    }
    /* An import of kind 0x04 (a tag, which this walk does not decode). */
    mod_begin();
    sec_begin();
    sec_name("env");
    sec_name("tag");
    g_sec[g_sec_len++] = 0x04;
    g_sec[g_sec_len++] = 0x00;
    ++g_sec_count;
    mod_import_section();
    if (wasm_imports_find_unknown(g_mod, g_len, stub_known, &ref) != WASM_IMPORTS_MALFORMED) {
        return __LINE__;
    }
    /* A count claiming more imports than the section holds. */
    mod_begin();
    sec_begin();
    sec_func("wasmos", "proc_exit");
    g_sec_count = 3;
    mod_import_section();
    if (wasm_imports_find_unknown(g_mod, g_len, stub_known, &ref) != WASM_IMPORTS_MALFORMED) {
        return __LINE__;
    }
    return 0;
}

/* --- wasmos_app_check_imports, through a real .wap ----------------------- */

/* The package header (wasmos_wap_format.h), shared with the packer. */
typedef wasmos_app_header_t test_header_t;

static uint8_t g_wap[1024];

/* An unsigned package named "t" whose payload is the module in g_mod, for the
 * subsystem `tag` with package flags `flags`. Returns its length. */
static uint32_t wap_build(const char* tag, uint32_t flags) {
    test_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    memcpy(hdr.magic, "WASMOSAP", 8);
    hdr.version = WASMOS_APP_VERSION;
    hdr.header_size = (uint16_t)sizeof(hdr);
    hdr.flags = flags;
    hdr.name_len = 1;
    hdr.entry_len = 1;
    hdr.wasm_size = g_len;
    hdr.mem_hint_count = 2;
    memcpy(hdr.subsystem_tag, tag, strlen(tag));
    uint32_t off = 0;
    memcpy(&g_wap[off], &hdr, sizeof(hdr));
    off += (uint32_t)sizeof(hdr);
    g_wap[off++] = 't';
    g_wap[off++] = 'm';
    uint32_t hints[6] = {WASMOS_APP_MEM_HINT_STACK, 3u, 0u, WASMOS_APP_MEM_HINT_HEAP, 5u, 0u};
    memcpy(&g_wap[off], hints, sizeof(hints));
    off += (uint32_t)sizeof(hints);
    memcpy(&g_wap[off], g_mod, g_len);
    off += g_len;
    return off;
}

static int test_admission_refuses_an_unknown_hostcall_with_its_code(void) {
    mod_begin();
    sec_begin();
    sec_func("wasmos", "proc_exit");
    sec_func("wasmos", "no_such_hostcall");
    mod_import_section();
    uint32_t len = wap_build(WASMOS_SUBSYSTEM_TAG_WASM, WASMOS_APP_FLAG_APP);
    wasmos_app_desc_t desc;
    if (wasmos_app_parse(g_wap, len, &desc) != 0) {
        return __LINE__;
    }
    return wasmos_app_check_imports(&desc) == WASMOS_ERR_PROC_SPAWN_UNKNOWN_HOSTCALL ? 0 : __LINE__;
}

static int test_admission_passes_known_hostcalls(void) {
    mod_begin();
    sec_begin();
    sec_func("wasmos", "proc_exit");
    sec_func("wasmos", "console_write");
    mod_import_section();
    uint32_t len = wap_build(WASMOS_SUBSYSTEM_TAG_WASM, WASMOS_APP_FLAG_APP);
    wasmos_app_desc_t desc;
    if (wasmos_app_parse(g_wap, len, &desc) != 0) {
        return __LINE__;
    }
    return wasmos_app_check_imports(&desc) == 0 ? 0 : __LINE__;
}

/* A module carrying an empty dylink.0 (MEM_INFO only, no NEEDED library). */
static const uint8_t k_dylink_no_needed[] = {
    0x00,
    0x0F,
    0x08,
    'd',
    'y',
    'l',
    'i',
    'n',
    'k',
    '.',
    '0', /* custom "dylink.0" */
    0x01,
    0x04,
    0x00,
    0x00,
    0x00,
    0x00, /* MEM_INFO, all 0 */
};

#if WASMOS_WASM_RUNTIME != 1
/* wasm3 loads no link set (docs/architecture/41-dynamic-libraries.md,
 * "Runtimes"): a module carrying dylink.0 is refused with the code that says
 * so, not admitted to fail at its first library import. This binary is the
 * wasm3 build (WASMOS_WASM_RUNTIME is not 1). */
static int test_admission_refuses_a_dylink_module_under_wasm3(void) {
    mod_begin();
    put(k_dylink_no_needed, sizeof(k_dylink_no_needed));
    uint32_t len = wap_build(WASMOS_SUBSYSTEM_TAG_WASM, WASMOS_APP_FLAG_APP);
    wasmos_app_desc_t desc;
    if (wasmos_app_parse(g_wap, len, &desc) != 0) {
        return __LINE__;
    }
    return wasmos_app_check_imports(&desc) == WASMOS_ERR_DL_RUNTIME ? 0 : __LINE__;
}

/* A module that imports its memory expects a link set to provide it. */
static int test_admission_refuses_an_imported_memory_under_wasm3(void) {
    mod_begin();
    sec_begin();
    sec_memory("env", "memory");
    mod_import_section();
    uint32_t len = wap_build(WASMOS_SUBSYSTEM_TAG_WASM, WASMOS_APP_FLAG_APP);
    wasmos_app_desc_t desc;
    if (wasmos_app_parse(g_wap, len, &desc) != 0) {
        return __LINE__;
    }
    return wasmos_app_check_imports(&desc) == WASMOS_ERR_DL_RUNTIME ? 0 : __LINE__;
}
#else
/* Regression: PR #660 review -- under WARP a dynamically linked module that
 * needs no library was admitted, then started as a single module and failed
 * without a named reason. It is refused at admission. */
static int test_admission_refuses_a_dylink_module_without_libraries_under_warp(void) {
    mod_begin();
    put(k_dylink_no_needed, sizeof(k_dylink_no_needed));
    uint32_t len = wap_build(WASMOS_SUBSYSTEM_TAG_WASM, WASMOS_APP_FLAG_APP);
    wasmos_app_desc_t desc;
    if (wasmos_app_parse(g_wap, len, &desc) != 0) {
        return __LINE__;
    }
    return wasmos_app_check_imports(&desc) == WASMOS_ERR_DL_UNSUPPORTED ? 0 : __LINE__;
}
#endif

/* A native image (only a driver or a service may be one) has no wasm imports
 * to judge, whatever its payload bytes. */
static int test_admission_does_not_judge_a_native_image(void) {
    mod_begin();
    sec_begin();
    sec_func("wasmos", "no_such_hostcall");
    mod_import_section();
    uint32_t len =
        wap_build(WASMOS_SUBSYSTEM_TAG_NATIVE, WASMOS_APP_FLAG_SERVICE | WASMOS_APP_FLAG_NATIVE);
    wasmos_app_desc_t desc;
    if (wasmos_app_parse(g_wap, len, &desc) != 0) {
        return __LINE__;
    }
    return wasmos_app_check_imports(&desc) == 0 ? 0 : __LINE__;
}

/* --- wasmos_app_check_link_set, over the dylink fixtures ----------------- */

/* tests/unit/fixtures/dylink (build.sh): main.wasm needs liba.wlp, which needs
 * libb.wlp; the .wlp files there are the bare modules. */
static const char* g_fixtures;

/* Reads fixture `name` into `buf`; returns its length, or 0. */
static uint32_t fixture_read(const char* name, uint8_t* buf, uint32_t cap) {
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", g_fixtures, name);
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return 0;
    }
    ssize_t n = read(fd, buf, cap);
    close(fd);
    return n <= 0 || (uint32_t)n == cap ? 0u : (uint32_t)n;
}

/* An unsigned package of the module `wasm` with package flags `flags`, into
 * `out`: named "t", with the entry "m" unless it is a library. Returns its
 * length. */
static uint32_t pkg_build(uint8_t* out, const uint8_t* wasm, uint32_t len, uint32_t flags) {
    int library = (flags & WASMOS_APP_FLAG_LIBRARY) != 0u;
    test_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    memcpy(hdr.magic, "WASMOSAP", 8);
    hdr.version = WASMOS_APP_VERSION;
    hdr.header_size = (uint16_t)sizeof(hdr);
    hdr.flags = flags;
    hdr.name_len = 1;
    hdr.entry_len = library ? 0u : 1u;
    hdr.wasm_size = len;
    memcpy(hdr.subsystem_tag, WASMOS_SUBSYSTEM_TAG_WASM, strlen(WASMOS_SUBSYSTEM_TAG_WASM));
    uint32_t off = 0;
    memcpy(&out[off], &hdr, sizeof(hdr));
    off += (uint32_t)sizeof(hdr);
    out[off++] = 't';
    if (!library) {
        out[off++] = 'm';
    }
    memcpy(&out[off], wasm, len);
    return off + len;
}

static uint8_t g_main_pkg[4096];
static uint8_t g_liba_pkg[4096];
static uint8_t g_libb_pkg[4096];
static wasmos_app_desc_t g_main_desc;
static wasmos_app_library_t g_link_libs[2];

/* The fixture link set as the process manager hands it over: the main package
 * parsed into g_main_desc, liba and libb (as `lib_flags` packages) in
 * g_link_libs in load order. Returns 0, or __LINE__. */
static int link_set_build(uint32_t lib_flags) {
    uint8_t wasm[4096];
    uint32_t len = fixture_read("main.wasm", wasm, sizeof(wasm));
    if (len == 0u) {
        return __LINE__;
    }
    uint32_t main_len = pkg_build(g_main_pkg, wasm, len, WASMOS_APP_FLAG_APP);
    if (wasmos_app_parse(g_main_pkg, main_len, &g_main_desc) != 0) {
        return __LINE__;
    }
    static const char* const names[2] = {"liba.wlp", "libb.wlp"};
    uint8_t* pkgs[2] = {g_liba_pkg, g_libb_pkg};
    for (uint32_t i = 0; i < 2u; ++i) {
        len = fixture_read(names[i], wasm, sizeof(wasm));
        if (len == 0u) {
            return __LINE__;
        }
        g_link_libs[i].blob = pkgs[i];
        g_link_libs[i].blob_size = pkg_build(pkgs[i], wasm, len, lib_flags);
        g_link_libs[i].soname = (const uint8_t*)names[i];
        g_link_libs[i].soname_len = (uint32_t)strlen(names[i]);
        g_link_libs[i].trust = WASMOS_APP_TRUST_UNSIGNED;
    }
    return 0;
}

#if WASMOS_WASM_RUNTIME == 1
/* A main module with NEEDED libraries is judged over its link set
 * (wasmos_app_check_link_set), not by wasmos_app_check_imports. */
static int test_admission_defers_a_main_module_with_libraries_under_warp(void) {
    int line = link_set_build(WASMOS_APP_FLAG_LIBRARY);
    if (line != 0) {
        return line;
    }
    return wasmos_app_check_imports(&g_main_desc) == 0 ? 0 : __LINE__;
}
#endif

/* The whole closure resolves: every member's imports bind to the link set. */
static int test_a_complete_link_set_is_admitted(void) {
    int line = link_set_build(WASMOS_APP_FLAG_LIBRARY);
    if (line != 0) {
        return line;
    }
    return wasmos_app_check_link_set(&g_main_desc, g_link_libs, 2u) == 0 ? 0 : __LINE__;
}

/* A library that liba names in NEEDED but that is not in the set. */
static int test_a_link_set_missing_a_needed_library_is_refused(void) {
    int line = link_set_build(WASMOS_APP_FLAG_LIBRARY);
    if (line != 0) {
        return line;
    }
    return wasmos_app_check_link_set(&g_main_desc, g_link_libs, 1u) == WASMOS_ERR_DL_NOT_FOUND
               ? 0
               : __LINE__;
}

/* An application package where a library is needed (doc 41, "Loading at
 * Spawn": a package that is not a library is refused as a NEEDED target). */
static int test_a_link_set_member_that_is_no_library_is_refused(void) {
    int line = link_set_build(WASMOS_APP_FLAG_APP);
    if (line != 0) {
        return line;
    }
    return wasmos_app_check_link_set(&g_main_desc, g_link_libs, 2u) == WASMOS_ERR_DL_NOT_LIBRARY
               ? 0
               : __LINE__;
}

/* A main module alone: its imports from liba resolve nowhere. */
static int test_a_link_set_without_its_libraries_is_refused(void) {
    int line = link_set_build(WASMOS_APP_FLAG_LIBRARY);
    if (line != 0) {
        return line;
    }
    return wasmos_app_check_link_set(&g_main_desc, 0, 0u) == WASMOS_ERR_DL_NOT_FOUND ? 0 : __LINE__;
}

int main(int argc, char** argv) {
    if (argc < 2) {
        printf("usage: test_wasm_imports <tests/unit/fixtures/dylink>\n");
        return 2;
    }
    g_fixtures = argv[1];
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_a_module_without_imports_has_none_unknown),
        WASMOS_TEST_CASE(test_known_function_imports_pass),
        WASMOS_TEST_CASE(test_the_first_unknown_function_import_is_named),
        WASMOS_TEST_CASE(test_the_module_name_counts),
        WASMOS_TEST_CASE(test_non_function_imports_are_skipped),
        WASMOS_TEST_CASE(test_a_truncated_import_section_is_malformed),
        WASMOS_TEST_CASE(test_bad_headers_lengths_and_kinds_are_malformed),
        WASMOS_TEST_CASE(test_admission_refuses_an_unknown_hostcall_with_its_code),
        WASMOS_TEST_CASE(test_admission_passes_known_hostcalls),
        WASMOS_TEST_CASE(test_admission_does_not_judge_a_native_image),
#if WASMOS_WASM_RUNTIME != 1
        WASMOS_TEST_CASE(test_admission_refuses_a_dylink_module_under_wasm3),
        WASMOS_TEST_CASE(test_admission_refuses_an_imported_memory_under_wasm3),
#else
        WASMOS_TEST_CASE(test_admission_refuses_a_dylink_module_without_libraries_under_warp),
        WASMOS_TEST_CASE(test_admission_defers_a_main_module_with_libraries_under_warp),
#endif
        WASMOS_TEST_CASE(test_a_complete_link_set_is_admitted),
        WASMOS_TEST_CASE(test_a_link_set_missing_a_needed_library_is_refused),
        WASMOS_TEST_CASE(test_a_link_set_member_that_is_no_library_is_refused),
        WASMOS_TEST_CASE(test_a_link_set_without_its_libraries_is_refused),
    };
    /* The kernel registers the built-in subsystems at boot; admission resolves
     * a package's subsystem through that registry. */
    if (wasmos_app_init_subsystems() != 0) {
        printf("test_wasm_imports: subsystem registry init failed\n");
        return 1;
    }
    int failures = wasmos_test_run_all(cases, (int)(sizeof(cases) / sizeof(cases[0])));
    if (failures != 0) {
        return 1;
    }
    printf("test_wasm_imports: ok\n");
    return 0;
}
