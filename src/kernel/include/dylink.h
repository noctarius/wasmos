/* dylink.h - Parsing, validating and planning link sets of dylink.0 modules.
 *
 * A link set is a main module and the libraries it needs, instantiated into one
 * process against one linear memory and one funcref table
 * (docs/architecture/41-dynamic-libraries.md). The format is the
 * WebAssembly tool-conventions dynamic-linking format (DynamicLinking.md,
 * "dylink.0"); this module narrows it to the link-set profile of doc 41 and
 * computes everything that does not depend on a runtime: where each module's
 * data, shadow stack and table elements go, in which order the modules are
 * initialised, and what each import binds to. The runtime's loader applies the
 * result.
 *
 * Nothing here allocates. Every string is borrowed from the module bytes,
 * length counted and not NUL-terminated; the module bytes outlive every value
 * derived from them. Every read is bounds-checked. Failures are packed codes of
 * the dl domain (abi/errors.yaml). */
#ifndef DYLINK_H
#define DYLINK_H

#include <stdint.h>

/* A length-counted string borrowed from the module bytes. */
typedef struct {
    const uint8_t* bytes;
    uint32_t len;
} dylink_str_t;

/* External kinds (WebAssembly core spec 5.5.5). */
#define DYLINK_KIND_FUNC 0x00u
#define DYLINK_KIND_TABLE 0x01u
#define DYLINK_KIND_MEMORY 0x02u
#define DYLINK_KIND_GLOBAL 0x03u

/* A parsed module: where its sections are, and what its dylink.0 section says.
 * Filled by dylink_module_parse; the pointers point into the module bytes. */
typedef struct {
    const uint8_t* wasm;
    uint32_t size;

    /* dylink.0 (DynamicLinking.md, "The dylink.0 Section"). has_dylink is 0 for
     * a module without one; its MEM_INFO fields are then 0. Alignments are
     * powers of two given as their log2, as in the section. */
    int has_dylink;
    uint32_t mem_size;
    uint32_t mem_align_log2;
    uint32_t table_size;
    uint32_t table_align_log2;
    /* WASM_DYLINK_NEEDED: needed_count names starting at `needed` (the
     * subsection payload after its count). The vectors below likewise start at
     * their first entry. */
    uint32_t needed_count;
    const uint8_t* needed;
    const uint8_t* needed_end;
    /* WASM_DYLINK_IMPORT_INFO: import_info_count entries starting at
     * `import_info`. */
    uint32_t import_info_count;
    const uint8_t* import_info;
    const uint8_t* import_info_end;

    /* Section bodies (after the section size), NULL when absent. */
    const uint8_t* types;
    const uint8_t* types_end;
    const uint8_t* imports;
    const uint8_t* imports_end;
    const uint8_t* functions;
    const uint8_t* functions_end;
    const uint8_t* globals;
    const uint8_t* globals_end;
    const uint8_t* exports;
    const uint8_t* exports_end;
    const uint8_t* datas; /* the data section body: the count, then the segments */
    const uint8_t* datas_end;

    uint32_t type_count;
    uint32_t import_count;
    uint32_t func_import_count;
    uint32_t global_import_count;
    uint32_t function_count; /* defined functions (function section) */
    uint32_t global_count;   /* defined globals (global section) */
    uint32_t export_count;

    int imports_memory;
    int imports_table;
    int defines_memory;
    int defines_table;
    /* The memory's limits: imported or defined, whichever the module has. */
    uint32_t memory_min_pages;
    uint32_t memory_max_pages;
    int memory_has_max;
    /* The table's minimum size: imported or defined. */
    uint32_t table_min;

    int has_start;
    uint32_t start_func;
} dylink_module_t;

/* One import (spec 5.5.5). For a function import `type_index` is its type; for
 * a global import `valtype` and `mutable_` describe it. */
typedef struct {
    dylink_str_t module;
    dylink_str_t name;
    uint8_t kind;
    uint32_t type_index;
    uint8_t valtype;
    uint8_t mutable_;
    /* Position among the module's imports of the same kind: the function or
     * global index the import occupies. */
    uint32_t index;
    /* WASM_SYMBOL_BINDING_WEAK in the dylink.0 IMPORT_INFO entry for it. */
    int weak;
} dylink_import_t;

/* One export (spec 5.5.10). */
typedef struct {
    dylink_str_t name;
    uint8_t kind;
    uint32_t index;
} dylink_export_t;

/* Parses the `size` module bytes at `wasm`: the header, every section's bounds,
 * the dylink.0 section, the import, function, global and export sections, and
 * validates the link-set profile that does not depend on the module's role (doc
 * 41, "The Link-Set Profile"): at most one memory and one table, imported or
 * defined; a funcref table; a memory that is neither shared nor 64-bit; data
 * segments active on memory 0; element segments of flag 0; no TLS. Returns 0,
 * WASMOS_ERR_DL_BAD_FORMAT, or WASMOS_ERR_DL_UNSUPPORTED. */
int32_t dylink_module_parse(const uint8_t* wasm, uint32_t size, dylink_module_t* out);

/* A position in one of a module's vectors; zero-initialise it to start at the
 * first entry. */
typedef struct {
    uint32_t offset;  /* bytes from the vector's first entry */
    uint32_t entry;   /* entries already returned */
    uint32_t funcs;   /* function imports already returned */
    uint32_t globals; /* global imports already returned */
} dylink_iter_t;

/* The next NEEDED name. Returns 1 with *out set, 0 after the last one. */
int dylink_needed_next(const dylink_module_t* m, dylink_iter_t* it, dylink_str_t* out);

/* The next import, with its IMPORT_INFO weak flag. Returns 1 with *out set, 0
 * after the last one. */
int dylink_import_next(const dylink_module_t* m, dylink_iter_t* it, dylink_import_t* out);

/* The export named `name` of kind `kind`. Returns 1 with *out set, 0 when the
 * module has none. */
int dylink_find_export(const dylink_module_t* m, dylink_str_t name, uint8_t kind,
                       dylink_export_t* out);

/* The encoding of function type `type_index` (spec 5.3.6: the parameter and
 * result vectors after the 0x60 tag) as a borrowed byte range, which compares
 * equal for equal signatures across modules. Returns 1, or 0 when the index is
 * out of range. */
int dylink_type_signature(const dylink_module_t* m, uint32_t type_index, dylink_str_t* out);

/* The type index of function `func_index` in the module's function index space
 * (imports first). Returns 1, or 0 when out of range. */
int dylink_func_type_index(const dylink_module_t* m, uint32_t func_index, uint32_t* out);

/* The type of global `global_index` (imports first) and, for a defined global
 * whose initialiser is an i32.const, its value. Returns 1 with *valtype set and
 * *has_const telling whether *value holds the constant; 0 when out of range. */
int dylink_global_info(const dylink_module_t* m, uint32_t global_index, uint8_t* valtype,
                       int* has_const, int32_t* value);

/* Whether the string equals the NUL-terminated `s`. */
int dylink_str_eq(dylink_str_t a, const char* s);

/* --- Link-set planning ---------------------------------------------------- */

/* One module of a link set. The caller fills the inputs; the planners fill the
 * outputs. A link set is an array of members in LOAD ORDER: the main module
 * first, then the libraries in breadth-first NEEDED order (doc 41, "Symbol
 * Resolution"). */
typedef struct {
    /* Inputs. */
    const dylink_module_t* module;
    /* The library's soname (its package file name); empty for the main module. */
    dylink_str_t soname;
    /* Bytes of shadow stack this module gets; 0 for a module that imports no
     * __stack_pointer. */
    uint32_t stack_size;

    /* Outputs of dylink_plan_layout. */
    uint32_t memory_base; /* bound to __memory_base */
    uint32_t table_base;  /* bound to __table_base */
    uint32_t stack_low;   /* the shadow stack is [stack_low, stack_high) */
    uint32_t stack_high;  /* bound to __stack_pointer (stacks grow down) */

    /* Scratch of dylink_plan_init_order. */
    uint32_t tarjan_index; /* 0 = not visited yet, else visit number + 1 */
    uint32_t tarjan_low;
    uint32_t tarjan_below; /* the member under this one on the SCC stack */
    int tarjan_on_stack;
} dylink_member_t;

/* Where the link set's memory regions are. A position-independent main module
 * (no memory or table of its own) is laid out like a library inside
 * [memory_start, memory_limit). A fixed-layout main module (it defines its
 * memory and table; doc 41, "Memory Layout") keeps its linked layout: its
 * bases are 0, it gets no shadow stack from the loader, and the libraries are
 * placed inside its library region [memory_start, memory_limit). */
typedef struct {
    uint32_t memory_start;
    uint32_t memory_limit;
    /* The first table slot the link set's elements may use: 1 for a
     * position-independent main module (slot 0 is the null entry), the main
     * module's own table size for a fixed-layout one. */
    uint32_t table_start;
    /* Table slots reserved after the modules' elements for GOT.func entries
     * (dylink_count_got_func). */
    uint32_t got_func_slots;
} dylink_layout_in_t;

typedef struct {
    /* The first byte after the last module's data and shadow stack: bound to a
     * position-independent main module's __heap_base. */
    uint32_t memory_end;
    /* The first GOT.func slot, and the table size the link set needs. */
    uint32_t got_func_base;
    uint32_t table_size;
} dylink_layout_out_t;

/* Whether member 0 is a fixed-layout main module (it defines its memory). */
int dylink_main_is_fixed(const dylink_member_t* members);

/* Checks every member's role (doc 41, "The Link-Set Profile"): a library
 * carries dylink.0, imports the memory and the table and defines neither; a
 * position-independent main module imports both; a fixed-layout main module
 * defines both. The data segments of every member but a fixed-layout main
 * module lie in its own data block: each one's offset is `global.get` of its
 * env.__memory_base import and its bytes end within the MEM_INFO size, since
 * the runtime copies them in the kernel where they say. Returns 0,
 * WASMOS_ERR_DL_UNSUPPORTED, or WASMOS_ERR_DL_DATA_SEGMENT. */
int32_t dylink_check_roles(const dylink_member_t* members, uint32_t count);

/* Places each member's data, shadow stack and table elements (doc 41, "Memory
 * Layout" and "Table Layout"): for a position-independent main module its
 * shadow stack, then its data; then, per library in load order, its data
 * (aligned per MEM_INFO) and its shadow stack (16-byte aligned). Table
 * elements follow table_start in load order, each module's aligned per
 * MEM_INFO, then the GOT.func slots. Returns 0, or WASMOS_ERR_DL_LAYOUT when it
 * does not fit memory_limit or 32 bits. */
int32_t dylink_plan_layout(dylink_member_t* members, uint32_t count, const dylink_layout_in_t* in,
                           dylink_layout_out_t* out);

/* The data block a library loaded into a running link set takes from the
 * program's allocator (doc 41, "Memory Layout" and "dlopen"): its data, then,
 * for a member with a stack_size, its shadow stack at the next 16 bytes. *size
 * is the block's bytes; *align the alignment its address needs, the module's
 * MEM_INFO alignment and at least 16, so the stack stays 16-byte aligned.
 * Returns 0, or WASMOS_ERR_DL_LAYOUT when the block exceeds 32 bits. */
int32_t dylink_block_need(const dylink_member_t* member, uint32_t* size, uint32_t* align);

/* Places a library loaded into a running link set: its data at `base` and its
 * shadow stack after it, as dylink_block_need sizes them, inside the block
 * [base, base + size); its table elements from `table_start`, aligned per
 * MEM_INFO, with *table_end the first slot after them. Sets the member's
 * memory_base, stack_low, stack_high and table_base. Returns 0,
 * WASMOS_ERR_DL_BAD_REQUEST for a block at 0, misaligned, smaller than the
 * library needs or past 32 bits, or WASMOS_ERR_DL_LAYOUT when the table slots
 * exceed 32 bits. Whether the block is the program's to give is the caller's
 * to check. */
int32_t dylink_plan_append(dylink_member_t* member, uint32_t base, uint32_t size,
                           uint32_t table_start, uint32_t* table_end);

/* The members dl_sym searches for a lookup on member `start` (doc 41,
 * "dlopen"), in search order, into `scope` (room for `count`): for the main
 * module (0) every member in load order; for a library, the library, then the
 * libraries its NEEDED list names, breadth-first, each once. Returns how many
 * it wrote; a NEEDED name no member has is skipped. */
uint32_t dylink_scope(const dylink_member_t* members, uint32_t count, uint32_t start,
                      uint32_t* scope);

/* A symbol dl_sym found: a function (`member`'s function `index`) or a data
 * symbol at absolute `address`. */
typedef struct {
    int is_func;
    uint32_t member;
    uint32_t index;
    uint32_t address;
} dylink_symbol_t;

/* The first definition of export `name` among the members `scope` lists, in
 * that order: a function, or a data symbol (an immutable i32 global, whose
 * value is relative to its module's memory_base). Returns 1 with *out set, or
 * 0 when none of them exports it. */
int dylink_find_symbol(const dylink_member_t* members, const uint32_t* scope, uint32_t scope_count,
                       dylink_str_t name, dylink_symbol_t* out);

/* The number of GOT.func imports across the link set: an upper bound on the
 * table slots their entries need. */
uint32_t dylink_count_got_func(const dylink_member_t* members, uint32_t count);

/* The member whose soname is `name`, or -1. */
int32_t dylink_find_member(const dylink_member_t* members, uint32_t count, dylink_str_t name);

/* The initialisation order (doc 41, "Initialisation"): dependencies first, in
 * reverse topological order over NEEDED; the members of a NEEDED cycle in load
 * order. Writes `count` member indices to `order`. Returns 0, or
 * WASMOS_ERR_DL_NOT_FOUND when a NEEDED name matches no member's soname. */
int32_t dylink_plan_init_order(dylink_member_t* members, uint32_t count, uint32_t* order);

/* --- Symbol resolution ---------------------------------------------------- */

/* What an import binds to. */
typedef enum {
    /* The link set's memory or funcref table. */
    DYLINK_BIND_LINK_MEMORY = 1,
    DYLINK_BIND_LINK_TABLE,
    /* A global whose value is `value`: __memory_base, __table_base,
     * __stack_pointer, a GOT.mem entry (an address), a GOT.func entry (a table
     * slot the loader fills with `member`'s function `index`), __heap_base,
     * __heap_end, or 0 for an unresolved weak symbol. */
    DYLINK_BIND_VALUE,
    /* Function `index` of member `member`. */
    DYLINK_BIND_FUNC,
    /* The runtime's host call module.name. */
    DYLINK_BIND_HOST,
    /* A function of the importing library's own native payload
     * (wasmos_native_lib.h): an import from DYLINK_NATIVE_MODULE. The
     * loader finds the export and checks its signature; `member` is the
     * importer. */
    DYLINK_BIND_NATIVE,
} dylink_bind_kind_t;

/* The import module a library's facade takes native functions from; equal to
 * WASMOS_NLIB_IMPORT_MODULE (wasmos_native_lib.h), which the loader asserts. */
#define DYLINK_NATIVE_MODULE "wasmos:native"

typedef struct {
    dylink_bind_kind_t kind;
    int32_t value;
    uint32_t member;
    uint32_t index;
    /* For a GOT.func entry: set, with member/index naming the function. */
    int got_func;
} dylink_binding_t;

/* Whether the runtime provides the function import module.name as a host call:
 * non-zero when it does. */
typedef int (*dylink_host_known_fn)(const uint8_t* module, uint32_t module_len, const uint8_t* name,
                                    uint32_t name_len);

/* What the import `imp` of member `importer` binds to (doc 41, "Symbol
 * Resolution"): the link-set globals by name; otherwise the first member in
 * load order that exports the symbol with a matching kind and type; otherwise,
 * for an `env` function, a host call; otherwise, when the import is weak, the
 * value 0 (for a function: a stub that traps when called). A function import
 * from DYLINK_NATIVE_MODULE never resolves to a member or a host call: in a
 * library it is DYLINK_BIND_NATIVE, weak or not, and in the main module, which
 * has no native payload, it is unresolved.
 * `heap_base`/`heap_end` are the values bound to GOT.mem.__heap_base and
 * GOT.mem.__heap_end. A GOT.func binding leaves `value` 0: the loader assigns
 * the table slot. Returns 0, WASMOS_ERR_DL_UNRESOLVED, WASMOS_ERR_DL_SIGNATURE,
 * or WASMOS_ERR_DL_UNSUPPORTED (an import of a kind or module the profile does
 * not know). */
int32_t dylink_resolve(const dylink_member_t* members, uint32_t count, uint32_t importer,
                       const dylink_import_t* imp, uint32_t heap_base, uint32_t heap_end,
                       dylink_host_known_fn host_known, dylink_binding_t* out);

#endif
