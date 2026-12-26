/* Host unit test for the link-set core (src/kernel/dylink.c, dylink.h):
 * parsing and profile validation of dylink.0 modules, the layout, init-order
 * and symbol-resolution planners (docs/architecture/41-dynamic-libraries.md).
 *
 * Two kinds of input:
 *  - real toolchain output, the fixtures in tests/unit/fixtures/dylink (built by
 *    its build.sh with LLVM 20): main.wasm NEEDS liba.wlp, which NEEDS libb.wlp;
 *    the directory is the first argument;
 *  - modules built byte by byte from the core spec's binary format (5.5) and
 *    DynamicLinking.md, for the cases a toolchain does not produce: malformed
 *    input, profile violations, cycles, signature mismatches.
 * Each case returns 0 to pass or __LINE__ to fail (test_shuffle.h). */

#include "dylink.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../abi/generated/c/wasmos_status.h"
#include "test_shuffle.h"

/* --- Fixtures ------------------------------------------------------------- */

typedef struct {
    uint8_t* bytes;
    uint32_t size;
} blob_t;

static const char* g_fixture_dir;
static blob_t g_main;
static blob_t g_liba;
static blob_t g_libb;

static blob_t load(const char* name) {
    char path[1024];
    blob_t b = {0, 0};
    snprintf(path, sizeof(path), "%s/%s", g_fixture_dir, name);
    FILE* f = fopen(path, "rb");
    if (!f) {
        printf("test_dylink: cannot open %s\n", path);
        exit(2);
    }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    b.bytes = malloc((size_t)n);
    if (!b.bytes || fread(b.bytes, 1, (size_t)n, f) != (size_t)n) {
        printf("test_dylink: cannot read %s\n", path);
        exit(2);
    }
    fclose(f);
    b.size = (uint32_t)n;
    return b;
}

static dylink_str_t S(const char* s) {
    dylink_str_t r = {(const uint8_t*)s, (uint32_t)strlen(s)};
    return r;
}

/* The fixture link set in load order: main, liba, libb. */
typedef struct {
    dylink_module_t mods[3];
    dylink_member_t members[3];
} fixture_set_t;

static int fixture_set(fixture_set_t* fs, uint32_t main_stack, uint32_t lib_stack) {
    memset(fs, 0, sizeof(*fs));
    if (dylink_module_parse(g_main.bytes, g_main.size, &fs->mods[0]) != 0 ||
        dylink_module_parse(g_liba.bytes, g_liba.size, &fs->mods[1]) != 0 ||
        dylink_module_parse(g_libb.bytes, g_libb.size, &fs->mods[2]) != 0) {
        return 0;
    }
    for (uint32_t i = 0; i < 3; ++i) {
        fs->members[i].module = &fs->mods[i];
        fs->members[i].stack_size = i == 0 ? main_stack : lib_stack;
    }
    fs->members[1].soname = S("liba.wlp");
    fs->members[2].soname = S("libb.wlp");
    return 1;
}

/* The import `module.name` of `m`. */
static int find_import(const dylink_module_t* m, const char* module, const char* name,
                       dylink_import_t* out) {
    dylink_iter_t it = {0};
    while (dylink_import_next(m, &it, out)) {
        if (dylink_str_eq(out->module, module) && dylink_str_eq(out->name, name)) {
            return 1;
        }
    }
    return 0;
}

static int host_none(const uint8_t* m, uint32_t ml, const uint8_t* n, uint32_t nl) {
    (void)m;
    (void)ml;
    (void)n;
    (void)nl;
    return 0;
}

/* Knows exactly env.host_fn and wasmos.proc_exit. */
static int host_some(const uint8_t* m, uint32_t ml, const uint8_t* n, uint32_t nl) {
    dylink_str_t mod = {m, ml};
    dylink_str_t name = {n, nl};
    return (dylink_str_eq(mod, "env") && dylink_str_eq(name, "host_fn")) ||
           (dylink_str_eq(mod, "wasmos") && dylink_str_eq(name, "proc_exit"));
}

/* --- A module builder ----------------------------------------------------- */

typedef struct {
    uint8_t b[1024];
    uint32_t n;
} buf_t;

static void put(buf_t* x, const void* p, uint32_t n) {
    memcpy(&x->b[x->n], p, n);
    x->n += n;
}

static void put_u8(buf_t* x, uint8_t v) {
    x->b[x->n++] = v;
}

static void put_leb(buf_t* x, uint32_t v) {
    do {
        uint8_t byte = v & 0x7Fu;
        v >>= 7;
        put_u8(x, (uint8_t)(byte | (v ? 0x80u : 0u)));
    } while (v);
}

static void put_name(buf_t* x, const char* s) {
    put_leb(x, (uint32_t)strlen(s));
    put(x, s, (uint32_t)strlen(s));
}

static void mod_begin(buf_t* m) {
    static const uint8_t header[8] = {0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00};
    m->n = 0;
    put(m, header, sizeof(header));
}

static void section(buf_t* m, uint8_t id, const buf_t* body) {
    put_u8(m, id);
    put_leb(m, body->n);
    put(m, body->b, body->n);
}

/* A dylink.0 custom section: MEM_INFO, then NEEDED when `needed` is given
 * (NULL-terminated), then IMPORT_INFO marking `weak_env_func` weak. */
static void dylink_section(buf_t* m, uint32_t mem_size, uint32_t mem_align, uint32_t table_size,
                           const char* const* needed, const char* weak_env_func) {
    buf_t body = {.n = 0};
    put_name(&body, "dylink.0");
    buf_t sub = {.n = 0};
    put_leb(&sub, mem_size);
    put_leb(&sub, mem_align);
    put_leb(&sub, table_size);
    put_leb(&sub, 0);
    put_u8(&body, 1);
    put_leb(&body, sub.n);
    put(&body, sub.b, sub.n);
    if (needed) {
        sub.n = 0;
        uint32_t count = 0;
        while (needed[count]) {
            count++;
        }
        put_leb(&sub, count);
        for (uint32_t i = 0; i < count; ++i) {
            put_name(&sub, needed[i]);
        }
        put_u8(&body, 2);
        put_leb(&body, sub.n);
        put(&body, sub.b, sub.n);
    }
    if (weak_env_func) {
        sub.n = 0;
        put_leb(&sub, 1);
        put_name(&sub, "env");
        put_name(&sub, weak_env_func);
        put_leb(&sub, 1);
        put_u8(&body, 4);
        put_leb(&body, sub.n);
        put(&body, sub.b, sub.n);
    }
    section(m, 0, &body);
}

/* Type section: type 0 = (i32)->i32, type 1 = (i32,i32)->i32. */
static void types_section(buf_t* m) {
    buf_t t = {.n = 0};
    put_leb(&t, 2);
    static const uint8_t t0[] = {0x60, 1, 0x7F, 1, 0x7F};
    static const uint8_t t1[] = {0x60, 2, 0x7F, 0x7F, 1, 0x7F};
    put(&t, t0, sizeof(t0));
    put(&t, t1, sizeof(t1));
    section(m, 1, &t);
}

/* Import section of a library: env.memory (limits `mem_flags`), the table, and
 * an optional env function import of type `func_type`. */
static void lib_imports(buf_t* m, uint8_t mem_flags, const char* env_func, uint32_t func_type) {
    buf_t s = {.n = 0};
    put_leb(&s, env_func ? 3 : 2);
    put_name(&s, "env");
    put_name(&s, "memory");
    put_u8(&s, 2);
    put_u8(&s, mem_flags);
    put_leb(&s, 1);
    if (mem_flags & 1u) {
        put_leb(&s, 2);
    }
    put_name(&s, "env");
    put_name(&s, "__indirect_function_table");
    put_u8(&s, 1);
    put_u8(&s, 0x70);
    put_u8(&s, 0);
    put_leb(&s, 0);
    if (env_func) {
        put_name(&s, "env");
        put_name(&s, env_func);
        put_u8(&s, 0);
        put_leb(&s, func_type);
    }
    section(m, 2, &s);
}

/* One defined function of type `type`, exported as `name`; `imported_funcs`
 * shifts its index. Includes the matching code section. */
static void lib_func(buf_t* m, uint32_t type, const char* name, uint32_t imported_funcs) {
    buf_t s = {.n = 0};
    put_leb(&s, 1);
    put_leb(&s, type);
    section(m, 3, &s);
    s.n = 0;
    put_leb(&s, 1);
    put_name(&s, name);
    put_u8(&s, 0);
    put_leb(&s, imported_funcs);
    section(m, 7, &s);
    s.n = 0;
    static const uint8_t body[] = {1, 3, 0x41, 0x00, 0x0B}; /* i32.const 0 */
    put_leb(&s, 1);
    put(&s, body, sizeof(body));
    section(m, 10, &s);
}

static buf_t g_m;
static dylink_module_t g_mod;

/* A library exporting `name` of type `type`, NEEDING `needed`. */
static void build_lib(buf_t* m, const char* name, uint32_t type, const char* const* needed) {
    mod_begin(m);
    dylink_section(m, 16, 2, 0, needed, NULL);
    types_section(m);
    lib_imports(m, 0, NULL, 0);
    lib_func(m, type, name, 0);
}

/* --- Parsing the fixtures ------------------------------------------------- */

static int test_parse_fixture_libraries(void) {
    dylink_module_t a;
    dylink_module_t b;
    if (dylink_module_parse(g_liba.bytes, g_liba.size, &a) != 0)
        return __LINE__;
    if (dylink_module_parse(g_libb.bytes, g_libb.size, &b) != 0)
        return __LINE__;
    if (!a.has_dylink || !b.has_dylink)
        return __LINE__;
    if (!a.imports_memory || !a.imports_table || a.defines_memory || a.defines_table)
        return __LINE__;
    /* libb.c: an int, a 32-int bss array and a flag, 16-byte aligned. */
    if (b.mem_size != 144 || b.mem_align_log2 != 4)
        return __LINE__;
    if (a.needed_count != 1 || b.needed_count != 0)
        return __LINE__;
    dylink_iter_t it = {0};
    dylink_str_t name;
    if (!dylink_needed_next(&a, &it, &name) || !dylink_str_eq(name, "libb.wlp"))
        return __LINE__;
    if (dylink_needed_next(&a, &it, &name))
        return __LINE__;
    dylink_import_t imp;
    if (!find_import(&a, "GOT.func", "a_optional", &imp) || !imp.weak)
        return __LINE__;
    if (!find_import(&a, "GOT.func", "main_callback", &imp) || imp.weak)
        return __LINE__;
    if (!find_import(&a, "env", "__stack_pointer", &imp) || !imp.mutable_)
        return __LINE__;
    return 0;
}

static int test_parse_fixture_main(void) {
    dylink_module_t m;
    if (dylink_module_parse(g_main.bytes, g_main.size, &m) != 0)
        return __LINE__;
    if (!m.has_dylink || !m.imports_memory || !m.imports_table || m.defines_memory)
        return __LINE__;
    dylink_iter_t it = {0};
    dylink_str_t name;
    if (!dylink_needed_next(&m, &it, &name) || !dylink_str_eq(name, "liba.wlp"))
        return __LINE__;
    dylink_import_t imp;
    if (!find_import(&m, "GOT.mem", "__heap_base", &imp))
        return __LINE__;
    if (!find_import(&m, "GOT.mem", "__heap_end", &imp))
        return __LINE__;
    dylink_export_t e;
    if (!dylink_find_export(&m, S("wasmos_main"), DYLINK_KIND_FUNC, &e))
        return __LINE__;
    if (!dylink_find_export(&m, S("main_value"), DYLINK_KIND_GLOBAL, &e))
        return __LINE__;
    if (dylink_find_export(&m, S("main_value"), DYLINK_KIND_FUNC, &e))
        return __LINE__;
    return 0;
}

static int test_every_truncation_is_bad_format(void) {
    /* Cutting a real module anywhere after its header never reads past the
     * cut: each prefix either parses (a cut between sections) or reports
     * BAD_FORMAT. */
    for (uint32_t n = 8; n < g_liba.size; ++n) {
        uint8_t* copy = malloc(n);
        memcpy(copy, g_liba.bytes, n);
        dylink_module_t m;
        int32_t rc = dylink_module_parse(copy, n, &m);
        free(copy);
        if (rc != 0 && rc != WASMOS_ERR_DL_BAD_FORMAT)
            return __LINE__;
    }
    dylink_module_t m;
    if (dylink_module_parse(g_liba.bytes, 4, &m) != WASMOS_ERR_DL_BAD_FORMAT)
        return __LINE__;
    return 0;
}

/* --- Profile validation --------------------------------------------------- */

static int test_shared_memory_is_unsupported(void) {
    mod_begin(&g_m);
    dylink_section(&g_m, 0, 0, 0, NULL, NULL);
    lib_imports(&g_m, 0x03, NULL, 0); /* has max + shared */
    if (dylink_module_parse(g_m.b, g_m.n, &g_mod) != WASMOS_ERR_DL_UNSUPPORTED)
        return __LINE__;
    return 0;
}

static int test_passive_data_is_unsupported(void) {
    mod_begin(&g_m);
    dylink_section(&g_m, 4, 2, 0, NULL, NULL);
    lib_imports(&g_m, 0, NULL, 0);
    buf_t s = {.n = 0};
    put_leb(&s, 1);
    put_leb(&s, 1); /* passive */
    put_leb(&s, 1);
    put_u8(&s, 0xAA);
    section(&g_m, 11, &s);
    if (dylink_module_parse(g_m.b, g_m.n, &g_mod) != WASMOS_ERR_DL_UNSUPPORTED)
        return __LINE__;
    return 0;
}

static int test_active_data_at_memory_base_parses(void) {
    mod_begin(&g_m);
    dylink_section(&g_m, 4, 2, 0, NULL, NULL);
    lib_imports(&g_m, 0, NULL, 0);
    buf_t s = {.n = 0};
    put_leb(&s, 1);
    put_leb(&s, 0);
    put_u8(&s, 0x23); /* global.get 0 */
    put_leb(&s, 0);
    put_u8(&s, 0x0B);
    put_leb(&s, 1);
    put_u8(&s, 0xAA);
    section(&g_m, 11, &s);
    if (dylink_module_parse(g_m.b, g_m.n, &g_mod) != 0)
        return __LINE__;
    return 0;
}

static int test_element_flag_other_than_zero_is_unsupported(void) {
    mod_begin(&g_m);
    dylink_section(&g_m, 0, 0, 1, NULL, NULL);
    lib_imports(&g_m, 0, NULL, 0);
    buf_t s = {.n = 0};
    put_leb(&s, 1);
    put_leb(&s, 1); /* passive element segment */
    put_u8(&s, 0x00);
    put_leb(&s, 0);
    section(&g_m, 9, &s);
    if (dylink_module_parse(g_m.b, g_m.n, &g_mod) != WASMOS_ERR_DL_UNSUPPORTED)
        return __LINE__;
    return 0;
}

static int test_tls_import_is_unsupported(void) {
    mod_begin(&g_m);
    dylink_section(&g_m, 0, 0, 0, NULL, NULL);
    buf_t s = {.n = 0};
    put_leb(&s, 1);
    put_name(&s, "env");
    put_name(&s, "__tls_base");
    put_u8(&s, 3);
    put_u8(&s, 0x7F);
    put_u8(&s, 1);
    section(&g_m, 2, &s);
    if (dylink_module_parse(g_m.b, g_m.n, &g_mod) != WASMOS_ERR_DL_UNSUPPORTED)
        return __LINE__;
    return 0;
}

static int test_second_memory_is_unsupported(void) {
    mod_begin(&g_m);
    dylink_section(&g_m, 0, 0, 0, NULL, NULL);
    lib_imports(&g_m, 0, NULL, 0);
    buf_t s = {.n = 0};
    put_leb(&s, 1);
    put_u8(&s, 0);
    put_leb(&s, 1);
    section(&g_m, 5, &s); /* a defined memory beside the imported one */
    if (dylink_module_parse(g_m.b, g_m.n, &g_mod) != WASMOS_ERR_DL_UNSUPPORTED)
        return __LINE__;
    return 0;
}

static int test_library_defining_memory_fails_roles(void) {
    /* Parses (a fixed-layout main module looks like this), but as a library
     * member the role check refuses it. */
    mod_begin(&g_m);
    dylink_section(&g_m, 0, 0, 0, NULL, NULL);
    buf_t s = {.n = 0};
    put_leb(&s, 1);
    put_u8(&s, 0);
    put_leb(&s, 1);
    section(&g_m, 5, &s);
    if (dylink_module_parse(g_m.b, g_m.n, &g_mod) != 0)
        return __LINE__;
    fixture_set_t fs;
    if (!fixture_set(&fs, 0, 0))
        return __LINE__;
    fs.members[2].module = &g_mod;
    if (dylink_check_roles(fs.members, 3) != WASMOS_ERR_DL_UNSUPPORTED)
        return __LINE__;
    fs.members[2].module = &fs.mods[2];
    if (dylink_check_roles(fs.members, 3) != 0)
        return __LINE__;
    return 0;
}

/* A library of MEM_INFO size 16 whose imports are env.memory, the table,
 * env.__memory_base (global 0) and env.__other_base (global 1, an i32 const),
 * with one active data segment of `len` bytes at the constant expression
 * `expr` (`expr_len` bytes, its `end` included). */
static void build_data_lib(const uint8_t* expr, uint32_t expr_len, uint32_t len) {
    mod_begin(&g_m);
    dylink_section(&g_m, 16, 2, 0, NULL, NULL);
    buf_t s = {.n = 0};
    put_leb(&s, 4);
    put_name(&s, "env");
    put_name(&s, "memory");
    put_u8(&s, 2);
    put_u8(&s, 0);
    put_leb(&s, 1);
    put_name(&s, "env");
    put_name(&s, "__indirect_function_table");
    put_u8(&s, 1);
    put_u8(&s, 0x70);
    put_u8(&s, 0);
    put_leb(&s, 0);
    put_name(&s, "env");
    put_name(&s, "__memory_base");
    put_u8(&s, 3);
    put_u8(&s, 0x7F);
    put_u8(&s, 0);
    put_name(&s, "env");
    put_name(&s, "__other_base");
    put_u8(&s, 3);
    put_u8(&s, 0x7F);
    put_u8(&s, 0);
    section(&g_m, 2, &s);
    s.n = 0;
    put_leb(&s, 1);
    put_leb(&s, 0);
    put(&s, expr, expr_len);
    put_leb(&s, len);
    for (uint32_t i = 0; i < len; ++i) {
        put_u8(&s, 0xAA);
    }
    section(&g_m, 11, &s);
}

/* The role check of the fixture main and liba with the module in g_m as the
 * third member. */
static int32_t roles_with_g_m(void) {
    fixture_set_t fs;
    if (dylink_module_parse(g_m.b, g_m.n, &g_mod) != 0 || !fixture_set(&fs, 0, 0)) {
        return 1;
    }
    fs.members[2].module = &g_mod;
    return dylink_check_roles(fs.members, 3);
}

/* The runtime copies a library's data segments into linear memory in the
 * kernel, where the library's own segments say, while it instantiates the
 * library; dl_load hands it a block, and a segment anywhere else -- an
 * absolute offset, another global, or past the block's MEM_INFO size -- would
 * store into whatever lies there, a read-only transfer-buffer window included
 * (a kernel fault). Only `global.get __memory_base` with the segment inside
 * MEM_INFO's size passes.
 * Regression: #1054 */
static int test_data_segment_must_lie_in_the_block(void) {
    static const uint8_t at_base[] = {0x23, 0x00, 0x0B};
    static const uint8_t absolute[] = {0x41, 0x80, 0x20, 0x0B}; /* i32.const 4096 */
    static const uint8_t other[] = {0x23, 0x01, 0x0B};
    build_data_lib(at_base, sizeof(at_base), 16);
    if (roles_with_g_m() != 0)
        return __LINE__;
    build_data_lib(absolute, sizeof(absolute), 16);
    if (roles_with_g_m() != WASMOS_ERR_DL_DATA_SEGMENT)
        return __LINE__;
    build_data_lib(other, sizeof(other), 16);
    if (roles_with_g_m() != WASMOS_ERR_DL_DATA_SEGMENT)
        return __LINE__;
    build_data_lib(at_base, sizeof(at_base), 17);
    if (roles_with_g_m() != WASMOS_ERR_DL_DATA_SEGMENT)
        return __LINE__;
    return 0;
}

/* --- Planning ------------------------------------------------------------- */

static int test_init_order_dependencies_first(void) {
    fixture_set_t fs;
    if (!fixture_set(&fs, 0, 0))
        return __LINE__;
    uint32_t order[3];
    if (dylink_plan_init_order(fs.members, 3, order) != 0)
        return __LINE__;
    if (order[0] != 2 || order[1] != 1 || order[2] != 0)
        return __LINE__;
    return 0;
}

static int test_init_order_missing_library_is_not_found(void) {
    fixture_set_t fs;
    if (!fixture_set(&fs, 0, 0))
        return __LINE__;
    uint32_t order[2];
    if (dylink_plan_init_order(fs.members, 2, order) != WASMOS_ERR_DL_NOT_FOUND)
        return __LINE__;
    return 0;
}

static int test_init_order_cycle_in_load_order(void) {
    /* main NEEDS x; x NEEDS y; y NEEDS x. Load order main, x, y; the cycle
     * {x, y} initialises in load order, before main. */
    static buf_t bx;
    static buf_t by;
    static buf_t bm;
    static const char* const need_x[] = {"x.wlp", NULL};
    static const char* const need_y[] = {"y.wlp", NULL};
    build_lib(&bx, "fx", 0, need_y);
    build_lib(&by, "fy", 0, need_x);
    build_lib(&bm, "fm", 0, need_x);
    dylink_module_t mods[3];
    dylink_member_t members[3];
    memset(members, 0, sizeof(members));
    if (dylink_module_parse(bm.b, bm.n, &mods[0]) != 0)
        return __LINE__;
    if (dylink_module_parse(bx.b, bx.n, &mods[1]) != 0)
        return __LINE__;
    if (dylink_module_parse(by.b, by.n, &mods[2]) != 0)
        return __LINE__;
    for (uint32_t i = 0; i < 3; ++i) {
        members[i].module = &mods[i];
    }
    members[1].soname = S("x.wlp");
    members[2].soname = S("y.wlp");
    uint32_t order[3];
    if (dylink_plan_init_order(members, 3, order) != 0)
        return __LINE__;
    if (order[0] != 1 || order[1] != 2 || order[2] != 0)
        return __LINE__;
    return 0;
}

static int test_layout_position_independent_main(void) {
    fixture_set_t fs;
    if (!fixture_set(&fs, 4096, 65536))
        return __LINE__;
    dylink_layout_in_t in = {1024, 1u << 20, 1, dylink_count_got_func(fs.members, 3)};
    dylink_layout_out_t out;
    if (in.got_func_slots != 2)
        return __LINE__; /* main_callback, a_optional */
    if (dylink_plan_layout(fs.members, 3, &in, &out) != 0)
        return __LINE__;
    const dylink_member_t* m = fs.members;
    /* main: shadow stack, then its data. */
    if (m[0].stack_low != 1024 || m[0].stack_high != 1024 + 4096)
        return __LINE__;
    if (m[0].memory_base != 1024 + 4096)
        return __LINE__;
    /* liba after main's data (4 bytes, align 4), then its stack. */
    if (m[1].memory_base != m[0].memory_base + fs.mods[0].mem_size)
        return __LINE__;
    if (m[1].stack_low < m[1].memory_base + fs.mods[1].mem_size)
        return __LINE__;
    if (m[1].stack_low % 16 != 0 || m[1].stack_high != m[1].stack_low + 65536)
        return __LINE__;
    /* libb 16-byte aligned after liba's stack, then its own stack. */
    if (m[2].memory_base % 16 != 0 || m[2].memory_base < m[1].stack_high)
        return __LINE__;
    if (out.memory_end != m[2].stack_high || out.memory_end % 16 != 0)
        return __LINE__;
    /* Table: main's one element at slot 1, liba has none, libb's one
     * (b_div) at slot 2, then the two GOT.func slots. */
    if (m[0].table_base != 1 || m[1].table_base != 2 || m[2].table_base != 2)
        return __LINE__;
    if (out.got_func_base != 3 || out.table_size != 5)
        return __LINE__;
    return 0;
}

static int test_layout_overflow_is_layout_error(void) {
    fixture_set_t fs;
    if (!fixture_set(&fs, 4096, 65536))
        return __LINE__;
    dylink_layout_in_t in = {1024, 1024 + 4096 + 64, 1, 0};
    dylink_layout_out_t out;
    if (dylink_plan_layout(fs.members, 3, &in, &out) != WASMOS_ERR_DL_LAYOUT)
        return __LINE__;
    in.memory_start = 0xFFFFFF00u;
    in.memory_limit = 0xFFFFFFFFu;
    if (dylink_plan_layout(fs.members, 3, &in, &out) != WASMOS_ERR_DL_LAYOUT)
        return __LINE__;
    return 0;
}

static int test_layout_fixed_main_uses_library_region(void) {
    /* A fixed-layout main module (defines memory and table) keeps bases 0; the
     * libraries go inside its library region. */
    mod_begin(&g_m);
    buf_t s = {.n = 0};
    put_leb(&s, 1);
    put_u8(&s, 0x70);
    put_u8(&s, 0);
    put_leb(&s, 3);
    section(&g_m, 4, &s);
    s.n = 0;
    put_leb(&s, 1);
    put_u8(&s, 0);
    put_leb(&s, 2);
    section(&g_m, 5, &s);
    if (dylink_module_parse(g_m.b, g_m.n, &g_mod) != 0)
        return __LINE__;
    fixture_set_t fs;
    if (!fixture_set(&fs, 0, 1024))
        return __LINE__;
    fs.members[0].module = &g_mod;
    if (dylink_check_roles(fs.members, 3) != 0)
        return __LINE__;
    if (!dylink_main_is_fixed(fs.members))
        return __LINE__;
    dylink_layout_in_t in = {0x10000, 0x20000, 3, 0};
    dylink_layout_out_t out;
    if (dylink_plan_layout(fs.members, 3, &in, &out) != 0)
        return __LINE__;
    if (fs.members[0].memory_base != 0 || fs.members[0].table_base != 0)
        return __LINE__;
    if (fs.members[1].memory_base != 0x10000 || fs.members[1].table_base != 3)
        return __LINE__;
    if (out.memory_end > 0x20000)
        return __LINE__;
    return 0;
}

/* --- A library appended to a running link set (dlopen) -------------------- */

static int test_block_need_covers_data_and_stack(void) {
    fixture_set_t fs;
    if (!fixture_set(&fs, 4096, 65536))
        return __LINE__;
    const dylink_module_t* b = &fs.mods[2];
    uint32_t size = 0;
    uint32_t align = 0;
    if (dylink_block_need(&fs.members[2], &size, &align) != 0)
        return __LINE__;
    /* Its data rounded to the stack's 16 bytes, then its 64 KiB stack; an
     * address aligned per MEM_INFO, never below 16. */
    uint32_t data = (b->mem_size + 15u) & ~15u;
    if (size != data + 65536u)
        return __LINE__;
    uint32_t want_align = 1u << b->mem_align_log2;
    if (align != (want_align < 16u ? 16u : want_align))
        return __LINE__;
    /* A library without a shadow stack needs its data alone. */
    fs.members[2].stack_size = 0;
    if (dylink_block_need(&fs.members[2], &size, &align) != 0 || size != data)
        return __LINE__;
    return 0;
}

static int test_plan_append_places_in_the_block(void) {
    fixture_set_t fs;
    if (!fixture_set(&fs, 4096, 65536))
        return __LINE__;
    dylink_member_t* m = &fs.members[2];
    uint32_t size = 0;
    uint32_t align = 0;
    if (dylink_block_need(m, &size, &align) != 0)
        return __LINE__;
    uint32_t base = 0x40000u;
    uint32_t table_end = 0;
    /* Table slot 7 rounded up to the module's table alignment. */
    if (dylink_plan_append(m, base, size, 7u, &table_end) != 0)
        return __LINE__;
    if (m->memory_base != base)
        return __LINE__;
    if (m->stack_low != base + ((fs.mods[2].mem_size + 15u) & ~15u) ||
        m->stack_high != m->stack_low + 65536u || m->stack_high != base + size)
        return __LINE__;
    uint32_t talign = 1u << fs.mods[2].table_align_log2;
    if (m->table_base != ((7u + talign - 1u) & ~(talign - 1u)) ||
        table_end != m->table_base + fs.mods[2].table_size)
        return __LINE__;
    return 0;
}

static int test_plan_append_refuses_a_bad_block(void) {
    fixture_set_t fs;
    if (!fixture_set(&fs, 4096, 65536))
        return __LINE__;
    dylink_member_t* m = &fs.members[2];
    uint32_t size = 0;
    uint32_t align = 0;
    uint32_t table_end = 0;
    if (dylink_block_need(m, &size, &align) != 0)
        return __LINE__;
    /* Too small, misaligned, at 0, or past 32 bits. */
    if (dylink_plan_append(m, 0x40000u, size - 1u, 1u, &table_end) != WASMOS_ERR_DL_BAD_REQUEST)
        return __LINE__;
    if (dylink_plan_append(m, 0x40000u + 8u, size, 1u, &table_end) != WASMOS_ERR_DL_BAD_REQUEST)
        return __LINE__;
    if (dylink_plan_append(m, 0u, size, 1u, &table_end) != WASMOS_ERR_DL_BAD_REQUEST)
        return __LINE__;
    if (dylink_plan_append(m, 0xFFFF0000u, size, 1u, &table_end) != WASMOS_ERR_DL_BAD_REQUEST)
        return __LINE__;
    /* libb has one element (b_div): no slot is left after 0xFFFFFFFF. */
    if (fs.mods[2].table_size != 1u)
        return __LINE__;
    if (dylink_plan_append(m, 0x40000u, size, 0xFFFFFFFFu, &table_end) != WASMOS_ERR_DL_LAYOUT)
        return __LINE__;
    return 0;
}

static int planned(fixture_set_t* fs);

static int test_scope_follows_needed(void) {
    fixture_set_t fs;
    if (!fixture_set(&fs, 4096, 65536))
        return __LINE__;
    uint32_t scope[3];
    /* The main module searches every member; liba itself then libb, which it
     * needs; libb itself alone. */
    if (dylink_scope(fs.members, 3, 0, scope) != 3 || scope[0] != 0 || scope[1] != 1 ||
        scope[2] != 2)
        return __LINE__;
    if (dylink_scope(fs.members, 3, 1, scope) != 2 || scope[0] != 1 || scope[1] != 2)
        return __LINE__;
    if (dylink_scope(fs.members, 3, 2, scope) != 1 || scope[0] != 2)
        return __LINE__;
    /* A NEEDED name no member has is skipped. */
    fs.members[2].soname = S("other.wlp");
    if (dylink_scope(fs.members, 3, 1, scope) != 1 || scope[0] != 1)
        return __LINE__;
    return 0;
}

static int test_find_symbol_in_scope(void) {
    fixture_set_t fs;
    if (!planned(&fs))
        return __LINE__;
    uint32_t scope[3];
    uint32_t n = dylink_scope(fs.members, 3, 1, scope);
    dylink_symbol_t sym;
    /* A function of a needed library. */
    if (!dylink_find_symbol(fs.members, scope, n, S("b_get"), &sym) || !sym.is_func ||
        sym.member != 2)
        return __LINE__;
    dylink_export_t e;
    if (!dylink_find_export(&fs.mods[2], S("b_get"), DYLINK_KIND_FUNC, &e) || sym.index != e.index)
        return __LINE__;
    /* A data symbol: its module-relative address plus its module's base. */
    uint8_t valtype = 0;
    int has_const = 0;
    int32_t rel = 0;
    if (!dylink_find_export(&fs.mods[2], S("b_value"), DYLINK_KIND_GLOBAL, &e) ||
        !dylink_global_info(&fs.mods[2], e.index, &valtype, &has_const, &rel))
        return __LINE__;
    if (!dylink_find_symbol(fs.members, scope, n, S("b_value"), &sym) || sym.is_func ||
        sym.address != (uint32_t)rel + fs.members[2].memory_base)
        return __LINE__;
    /* The main module is outside liba's scope, inside its own. */
    if (dylink_find_symbol(fs.members, scope, n, S("main_callback"), &sym))
        return __LINE__;
    n = dylink_scope(fs.members, 3, 0, scope);
    if (!dylink_find_symbol(fs.members, scope, n, S("main_callback"), &sym) || !sym.is_func ||
        sym.member != 0)
        return __LINE__;
    if (dylink_find_symbol(fs.members, scope, n, S("no_such_symbol"), &sym))
        return __LINE__;
    return 0;
}

/* --- Resolution ----------------------------------------------------------- */

static int resolve(fixture_set_t* fs, uint32_t count, uint32_t importer, const char* module,
                   const char* name, dylink_host_known_fn host, dylink_binding_t* b, int32_t* rc) {
    dylink_import_t imp;
    if (!find_import(fs->members[importer].module, module, name, &imp)) {
        return 0;
    }
    *rc = dylink_resolve(fs->members, count, importer, &imp, 0x5000, 0x9000, host, b);
    return 1;
}

static int planned(fixture_set_t* fs) {
    if (!fixture_set(fs, 4096, 65536))
        return 0;
    dylink_layout_in_t in = {1024, 1u << 20, 1, dylink_count_got_func(fs->members, 3)};
    dylink_layout_out_t out;
    return dylink_plan_layout(fs->members, 3, &in, &out) == 0;
}

static int test_resolve_link_globals(void) {
    fixture_set_t fs;
    if (!planned(&fs))
        return __LINE__;
    dylink_binding_t b;
    int32_t rc;
    if (!resolve(&fs, 3, 1, "env", "memory", host_none, &b, &rc) || rc != 0 ||
        b.kind != DYLINK_BIND_LINK_MEMORY)
        return __LINE__;
    if (!resolve(&fs, 3, 1, "env", "__indirect_function_table", host_none, &b, &rc) || rc != 0 ||
        b.kind != DYLINK_BIND_LINK_TABLE)
        return __LINE__;
    if (!resolve(&fs, 3, 1, "env", "__memory_base", host_none, &b, &rc) || rc != 0 ||
        b.kind != DYLINK_BIND_VALUE || (uint32_t)b.value != fs.members[1].memory_base)
        return __LINE__;
    if (!resolve(&fs, 3, 1, "env", "__stack_pointer", host_none, &b, &rc) || rc != 0 ||
        (uint32_t)b.value != fs.members[1].stack_high)
        return __LINE__;
    if (!resolve(&fs, 3, 0, "GOT.mem", "__heap_base", host_none, &b, &rc) || rc != 0 ||
        b.value != 0x5000)
        return __LINE__;
    if (!resolve(&fs, 3, 0, "GOT.mem", "__heap_end", host_none, &b, &rc) || rc != 0 ||
        b.value != 0x9000)
        return __LINE__;
    return 0;
}

static int test_resolve_data_symbols_are_absolute(void) {
    fixture_set_t fs;
    if (!planned(&fs))
        return __LINE__;
    dylink_binding_t b;
    int32_t rc;
    /* liba's GOT.mem.b_value: inside libb's data. */
    if (!resolve(&fs, 3, 1, "GOT.mem", "b_value", host_none, &b, &rc) || rc != 0)
        return __LINE__;
    uint32_t base = fs.members[2].memory_base;
    if ((uint32_t)b.value < base || (uint32_t)b.value >= base + fs.mods[2].mem_size)
        return __LINE__;
    /* main's GOT.mem.a_counter: inside liba's data. */
    if (!resolve(&fs, 3, 0, "GOT.mem", "a_counter", host_none, &b, &rc) || rc != 0)
        return __LINE__;
    base = fs.members[1].memory_base;
    if ((uint32_t)b.value < base || (uint32_t)b.value >= base + fs.mods[1].mem_size)
        return __LINE__;
    return 0;
}

static int test_resolve_functions_across_modules(void) {
    fixture_set_t fs;
    if (!planned(&fs))
        return __LINE__;
    dylink_binding_t b;
    int32_t rc;
    dylink_export_t e;
    /* main -> liba */
    if (!resolve(&fs, 3, 0, "env", "a_apply", host_none, &b, &rc) || rc != 0)
        return __LINE__;
    if (!dylink_find_export(&fs.mods[1], S("a_apply"), DYLINK_KIND_FUNC, &e))
        return __LINE__;
    if (b.kind != DYLINK_BIND_FUNC || b.member != 1 || b.index != e.index)
        return __LINE__;
    /* liba -> libb */
    if (!resolve(&fs, 3, 1, "env", "b_get", host_none, &b, &rc) || rc != 0)
        return __LINE__;
    if (b.kind != DYLINK_BIND_FUNC || b.member != 2)
        return __LINE__;
    /* liba -> main (a callback into the main module) */
    if (!resolve(&fs, 3, 1, "env", "main_callback", host_none, &b, &rc) || rc != 0)
        return __LINE__;
    if (b.kind != DYLINK_BIND_FUNC || b.member != 0)
        return __LINE__;
    /* GOT.func: the function to put in a table slot. */
    if (!resolve(&fs, 3, 1, "GOT.func", "main_callback", host_none, &b, &rc) || rc != 0)
        return __LINE__;
    if (b.kind != DYLINK_BIND_VALUE || !b.got_func || b.member != 0)
        return __LINE__;
    return 0;
}

static int test_resolve_weak_unresolved_is_zero(void) {
    fixture_set_t fs;
    if (!planned(&fs))
        return __LINE__;
    dylink_binding_t b;
    int32_t rc;
    if (!resolve(&fs, 3, 1, "GOT.func", "a_optional", host_none, &b, &rc) || rc != 0)
        return __LINE__;
    if (b.kind != DYLINK_BIND_VALUE || b.value != 0 || b.got_func)
        return __LINE__;
    return 0;
}

static int test_resolve_missing_symbol_is_unresolved(void) {
    fixture_set_t fs;
    if (!planned(&fs))
        return __LINE__;
    dylink_binding_t b;
    int32_t rc;
    /* Without libb in the set, liba's b_get and b_value are defined nowhere. */
    if (!resolve(&fs, 2, 1, "env", "b_get", host_none, &b, &rc) || rc != WASMOS_ERR_DL_UNRESOLVED)
        return __LINE__;
    if (!resolve(&fs, 2, 1, "GOT.mem", "b_value", host_none, &b, &rc) ||
        rc != WASMOS_ERR_DL_UNRESOLVED)
        return __LINE__;
    return 0;
}

static int test_resolve_falls_back_to_host_calls(void) {
    /* A library importing env.host_fn, which no module defines but the runtime
     * provides. */
    mod_begin(&g_m);
    dylink_section(&g_m, 0, 0, 0, NULL, NULL);
    types_section(&g_m);
    lib_imports(&g_m, 0, "host_fn", 0);
    if (dylink_module_parse(g_m.b, g_m.n, &g_mod) != 0)
        return __LINE__;
    fixture_set_t fs;
    if (!planned(&fs))
        return __LINE__;
    fs.members[2].module = &g_mod;
    dylink_import_t imp;
    if (!find_import(&g_mod, "env", "host_fn", &imp))
        return __LINE__;
    dylink_binding_t b;
    if (dylink_resolve(fs.members, 3, 2, &imp, 0, 0, host_some, &b) != 0 ||
        b.kind != DYLINK_BIND_HOST)
        return __LINE__;
    if (dylink_resolve(fs.members, 3, 2, &imp, 0, 0, host_none, &b) != WASMOS_ERR_DL_UNRESOLVED)
        return __LINE__;
    return 0;
}

static int host_all(const uint8_t* m, uint32_t ml, const uint8_t* n, uint32_t nl) {
    (void)m;
    (void)ml;
    (void)n;
    (void)nl;
    return 1;
}

static int test_resolve_native_imports_bind_to_the_importers_payload(void) {
    /* x exports f; y imports wasmos:native.f. The import is y's own native
     * payload's, whatever the link set exports under that name and whatever
     * host calls the runtime knows; the main module has no payload. */
    static buf_t bx;
    build_lib(&bx, "f", 0, NULL);
    static dylink_module_t mods[3];
    dylink_member_t members[3];
    memset(members, 0, sizeof(members));
    for (uint32_t i = 0; i < 3; ++i) {
        if (dylink_module_parse(bx.b, bx.n, &mods[i]) != 0)
            return __LINE__;
        members[i].module = &mods[i];
    }
    dylink_import_t imp;
    memset(&imp, 0, sizeof(imp));
    imp.module.bytes = (const uint8_t*)DYLINK_NATIVE_MODULE;
    imp.module.len = (uint32_t)strlen(DYLINK_NATIVE_MODULE);
    imp.name.bytes = (const uint8_t*)"f";
    imp.name.len = 1;
    imp.kind = DYLINK_KIND_FUNC;
    dylink_binding_t b;
    for (int weak = 0; weak < 2; ++weak) {
        imp.weak = weak;
        memset(&b, 0, sizeof(b));
        if (dylink_resolve(members, 3, 2, &imp, 0, 0, host_all, &b) != 0 ||
            b.kind != DYLINK_BIND_NATIVE || b.member != 2u)
            return __LINE__;
        if (dylink_resolve(members, 3, 1, &imp, 0, 0, host_none, &b) != 0 ||
            b.kind != DYLINK_BIND_NATIVE || b.member != 1u)
            return __LINE__;
    }
    imp.weak = 0;
    if (dylink_resolve(members, 3, 0, &imp, 0, 0, host_all, &b) != WASMOS_ERR_DL_UNRESOLVED)
        return __LINE__;
    return 0;
}

static int test_resolve_signature_mismatch(void) {
    /* x exports f of type (i32)->i32; y imports env.f as (i32,i32)->i32. */
    static buf_t bx;
    static buf_t by;
    build_lib(&bx, "f", 0, NULL);
    mod_begin(&by);
    dylink_section(&by, 0, 0, 0, NULL, NULL);
    types_section(&by);
    lib_imports(&by, 0, "f", 1);
    dylink_module_t mods[2];
    dylink_member_t members[2];
    memset(members, 0, sizeof(members));
    if (dylink_module_parse(bx.b, bx.n, &mods[0]) != 0)
        return __LINE__;
    if (dylink_module_parse(by.b, by.n, &mods[1]) != 0)
        return __LINE__;
    members[0].module = &mods[0];
    members[1].module = &mods[1];
    dylink_import_t imp;
    if (!find_import(&mods[1], "env", "f", &imp))
        return __LINE__;
    dylink_binding_t b;
    if (dylink_resolve(members, 2, 1, &imp, 0, 0, host_none, &b) != WASMOS_ERR_DL_SIGNATURE)
        return __LINE__;
    return 0;
}

static int test_resolve_first_definition_wins(void) {
    /* Both x and y export f; the earlier member in load order is bound, so a
     * library loaded first interposes on a later one. */
    static buf_t bx;
    static buf_t by;
    static buf_t bz;
    build_lib(&bx, "f", 0, NULL);
    build_lib(&by, "f", 0, NULL);
    mod_begin(&bz);
    dylink_section(&bz, 0, 0, 0, NULL, NULL);
    types_section(&bz);
    lib_imports(&bz, 0, "f", 0);
    dylink_module_t mods[3];
    dylink_member_t members[3];
    memset(members, 0, sizeof(members));
    if (dylink_module_parse(bz.b, bz.n, &mods[0]) != 0)
        return __LINE__;
    if (dylink_module_parse(bx.b, bx.n, &mods[1]) != 0)
        return __LINE__;
    if (dylink_module_parse(by.b, by.n, &mods[2]) != 0)
        return __LINE__;
    for (uint32_t i = 0; i < 3; ++i) {
        members[i].module = &mods[i];
    }
    dylink_import_t imp;
    if (!find_import(&mods[0], "env", "f", &imp))
        return __LINE__;
    dylink_binding_t b;
    if (dylink_resolve(members, 3, 0, &imp, 0, 0, host_none, &b) != 0)
        return __LINE__;
    if (b.kind != DYLINK_BIND_FUNC || b.member != 1)
        return __LINE__;
    return 0;
}

static int test_resolve_weak_function_without_definition(void) {
    mod_begin(&g_m);
    dylink_section(&g_m, 0, 0, 0, NULL, "maybe");
    types_section(&g_m);
    lib_imports(&g_m, 0, "maybe", 0);
    if (dylink_module_parse(g_m.b, g_m.n, &g_mod) != 0)
        return __LINE__;
    dylink_member_t member = {0};
    member.module = &g_mod;
    dylink_import_t imp;
    if (!find_import(&g_mod, "env", "maybe", &imp) || !imp.weak)
        return __LINE__;
    dylink_binding_t b;
    if (dylink_resolve(&member, 1, 0, &imp, 0, 0, host_none, &b) != 0)
        return __LINE__;
    if (b.kind != DYLINK_BIND_VALUE || b.value != 0)
        return __LINE__;
    return 0;
}

int main(int argc, char** argv) {
    if (argc < 2) {
        printf("usage: test_dylink <fixture dir>\n");
        return 2;
    }
    g_fixture_dir = argv[1];
    g_main = load("main.wasm");
    g_liba = load("liba.wlp");
    g_libb = load("libb.wlp");
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_parse_fixture_libraries),
        WASMOS_TEST_CASE(test_parse_fixture_main),
        WASMOS_TEST_CASE(test_every_truncation_is_bad_format),
        WASMOS_TEST_CASE(test_shared_memory_is_unsupported),
        WASMOS_TEST_CASE(test_passive_data_is_unsupported),
        WASMOS_TEST_CASE(test_active_data_at_memory_base_parses),
        WASMOS_TEST_CASE(test_element_flag_other_than_zero_is_unsupported),
        WASMOS_TEST_CASE(test_tls_import_is_unsupported),
        WASMOS_TEST_CASE(test_second_memory_is_unsupported),
        WASMOS_TEST_CASE(test_library_defining_memory_fails_roles),
        WASMOS_TEST_CASE(test_data_segment_must_lie_in_the_block),
        WASMOS_TEST_CASE(test_init_order_dependencies_first),
        WASMOS_TEST_CASE(test_init_order_missing_library_is_not_found),
        WASMOS_TEST_CASE(test_init_order_cycle_in_load_order),
        WASMOS_TEST_CASE(test_layout_position_independent_main),
        WASMOS_TEST_CASE(test_layout_overflow_is_layout_error),
        WASMOS_TEST_CASE(test_layout_fixed_main_uses_library_region),
        WASMOS_TEST_CASE(test_block_need_covers_data_and_stack),
        WASMOS_TEST_CASE(test_plan_append_places_in_the_block),
        WASMOS_TEST_CASE(test_plan_append_refuses_a_bad_block),
        WASMOS_TEST_CASE(test_scope_follows_needed),
        WASMOS_TEST_CASE(test_find_symbol_in_scope),
        WASMOS_TEST_CASE(test_resolve_link_globals),
        WASMOS_TEST_CASE(test_resolve_data_symbols_are_absolute),
        WASMOS_TEST_CASE(test_resolve_functions_across_modules),
        WASMOS_TEST_CASE(test_resolve_weak_unresolved_is_zero),
        WASMOS_TEST_CASE(test_resolve_missing_symbol_is_unresolved),
        WASMOS_TEST_CASE(test_resolve_falls_back_to_host_calls),
        WASMOS_TEST_CASE(test_resolve_signature_mismatch),
        WASMOS_TEST_CASE(test_resolve_native_imports_bind_to_the_importers_payload),
        WASMOS_TEST_CASE(test_resolve_first_definition_wins),
        WASMOS_TEST_CASE(test_resolve_weak_function_without_definition),
    };
    int failures = wasmos_test_run_all(cases, (int)(sizeof(cases) / sizeof(cases[0])));
    if (failures != 0) {
        return 1;
    }
    printf("test_dylink: ok\n");
    return 0;
}
