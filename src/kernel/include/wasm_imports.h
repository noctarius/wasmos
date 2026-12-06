/* wasm_imports.h - Walking a wasm module's function imports. */
#ifndef WASM_IMPORTS_H
#define WASM_IMPORTS_H

#include <stdint.h>

/* One import's module and field names: borrowed from the module bytes, length
 * counted, not NUL-terminated, and not validated as UTF-8. */
typedef struct {
    const uint8_t* module;
    uint32_t module_len;
    const uint8_t* name;
    uint32_t name_len;
} wasm_import_ref_t;

/* Whether a runtime provides the function import module.name: non-zero when it
 * does. */
typedef int (*wasm_import_known_fn)(const uint8_t* module, uint32_t module_len, const uint8_t* name,
                                    uint32_t name_len);

#define WASM_IMPORTS_ALL_KNOWN 0
#define WASM_IMPORTS_UNKNOWN 1
#define WASM_IMPORTS_MALFORMED (-1)

/* Walks the import section of the `size` module bytes at `wasm` (WebAssembly
 * core spec 5.5.10) and asks `known` about each FUNCTION import, in section
 * order; table, memory and global imports are skipped. Returns
 * WASM_IMPORTS_UNKNOWN with *out naming the first function import `known`
 * rejects, WASM_IMPORTS_ALL_KNOWN when it accepts all of them (or the module
 * has no import section), and WASM_IMPORTS_MALFORMED when the header, a section
 * or an import entry does not fit the bytes or uses an unknown kind -- the
 * runtime then refuses the module itself. Every read is bounds-checked; `wasm`
 * is only read. */
int wasm_imports_find_unknown(const uint8_t* wasm, uint32_t size, wasm_import_known_fn known,
                              wasm_import_ref_t* out);

#endif
