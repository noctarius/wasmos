/* wasm_imports.c - Walking a wasm module's function imports (wasm_imports.h). */
#include "wasm_imports.h"

#define WASM_SECTION_IMPORT 2u
#define WASM_IMPORT_FUNC 0x00u
#define WASM_IMPORT_TABLE 0x01u
#define WASM_IMPORT_MEMORY 0x02u
#define WASM_IMPORT_GLOBAL 0x03u

/* A bounded reader over the module bytes; `ok` drops to 0 on the first read
 * past `end`, after which every read returns 0. */
typedef struct {
    const uint8_t* p;
    const uint8_t* end;
    int ok;
} wasm_reader_t;

static uint8_t rd_byte(wasm_reader_t* r) {
    if (!r->ok || r->p >= r->end) {
        r->ok = 0;
        return 0;
    }
    return *r->p++;
}

/* An unsigned LEB128 of at most 32 bits (spec 5.2.2: at most 5 bytes, and the
 * fifth carries no bits above bit 31). */
static uint32_t rd_u32(wasm_reader_t* r) {
    uint32_t value = 0;
    for (uint32_t i = 0; i < 5u; ++i) {
        uint8_t b = rd_byte(r);
        if (i == 4u && (b & 0xF0u) != 0u) {
            r->ok = 0;
            return 0;
        }
        value |= (uint32_t)(b & 0x7Fu) << (7u * i);
        if ((b & 0x80u) == 0u) {
            return value;
        }
    }
    r->ok = 0;
    return 0;
}

/* `len` bytes in place: their start, or NULL when they do not fit. */
static const uint8_t* rd_bytes(wasm_reader_t* r, uint32_t len) {
    if (!r->ok || (uint64_t)len > (uint64_t)(r->end - r->p)) {
        r->ok = 0;
        return 0;
    }
    const uint8_t* at = r->p;
    r->p += len;
    return at;
}

/* A limits record (spec 5.3.7): a flag byte, a minimum, and a maximum when bit 0
 * of the flag is set. */
static void skip_limits(wasm_reader_t* r) {
    uint8_t flags = rd_byte(r);
    (void)rd_u32(r);
    if ((flags & 0x01u) != 0u) {
        (void)rd_u32(r);
    }
}

int wasm_imports_find_unknown(const uint8_t* wasm, uint32_t size, wasm_import_known_fn known,
                              wasm_import_ref_t* out) {
    static const uint8_t k_header[8] = {0x00u, 0x61u, 0x73u, 0x6Du, 0x01u, 0x00u, 0x00u, 0x00u};
    if (!wasm || !known || !out || size < sizeof(k_header)) {
        return WASM_IMPORTS_MALFORMED;
    }
    for (uint32_t i = 0; i < sizeof(k_header); ++i) {
        if (wasm[i] != k_header[i]) {
            return WASM_IMPORTS_MALFORMED;
        }
    }
    wasm_reader_t r = {wasm + sizeof(k_header), wasm + size, 1};
    while (r.ok && r.p < r.end) {
        uint8_t id = rd_byte(&r);
        uint32_t section_size = rd_u32(&r);
        const uint8_t* body = rd_bytes(&r, section_size);
        if (!body) {
            return WASM_IMPORTS_MALFORMED;
        }
        if (id != WASM_SECTION_IMPORT) {
            continue;
        }
        wasm_reader_t s = {body, body + section_size, 1};
        uint32_t count = rd_u32(&s);
        for (uint32_t i = 0; i < count && s.ok; ++i) {
            wasm_import_ref_t ref;
            ref.module_len = rd_u32(&s);
            ref.module = rd_bytes(&s, ref.module_len);
            ref.name_len = rd_u32(&s);
            ref.name = rd_bytes(&s, ref.name_len);
            uint8_t kind = rd_byte(&s);
            if (!s.ok) {
                break;
            }
            switch (kind) {
            case WASM_IMPORT_FUNC:
                (void)rd_u32(&s); /* type index */
                if (s.ok && !known(ref.module, ref.module_len, ref.name, ref.name_len)) {
                    *out = ref;
                    return WASM_IMPORTS_UNKNOWN;
                }
                break;
            case WASM_IMPORT_TABLE:
                (void)rd_byte(&s); /* reference type */
                skip_limits(&s);
                break;
            case WASM_IMPORT_MEMORY:
                skip_limits(&s);
                break;
            case WASM_IMPORT_GLOBAL:
                (void)rd_byte(&s); /* value type */
                (void)rd_byte(&s); /* mutability */
                break;
            default:
                return WASM_IMPORTS_MALFORMED;
            }
        }
        /* One import section per module (spec 5.5.2). */
        return s.ok ? WASM_IMPORTS_ALL_KNOWN : WASM_IMPORTS_MALFORMED;
    }
    return r.ok ? WASM_IMPORTS_ALL_KNOWN : WASM_IMPORTS_MALFORMED;
}
