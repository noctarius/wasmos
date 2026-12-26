/* dylink.c - Parsing, validating and planning link sets of dylink.0 modules
 * (dylink.h; docs/architecture/41-dynamic-libraries.md). */
#include "dylink.h"

#include "../../abi/generated/c/wasmos_status.h"

/* Section ids (WebAssembly core spec 5.5.2). */
#define SEC_CUSTOM 0u
#define SEC_TYPE 1u
#define SEC_IMPORT 2u
#define SEC_FUNCTION 3u
#define SEC_TABLE 4u
#define SEC_MEMORY 5u
#define SEC_GLOBAL 6u
#define SEC_EXPORT 7u
#define SEC_START 8u
#define SEC_ELEMENT 9u
#define SEC_CODE 10u
#define SEC_DATA 11u
#define SEC_DATACOUNT 12u
#define SEC_TAG 13u

/* dylink.0 subsection types and symbol flags (DynamicLinking.md). */
#define DYLINK_MEM_INFO 1u
#define DYLINK_NEEDED 2u
#define DYLINK_IMPORT_INFO 4u
#define DYLINK_SYMBOL_BINDING_WEAK 0x1u

/* Value and reference types (spec 5.3). */
#define VALTYPE_I32 0x7Fu
#define REFTYPE_FUNCREF 0x70u

/* Limits flags (spec 5.3.7; threads proposal bit 1 = shared; memory64 bit 2). */
#define LIMITS_HAS_MAX 0x01u
#define LIMITS_SHARED 0x02u
#define LIMITS_64 0x04u

/* Opcodes that appear in a constant expression of a profile module. */
#define OP_END 0x0Bu
#define OP_GLOBAL_GET 0x23u
#define OP_I32_CONST 0x41u
#define OP_I64_CONST 0x42u

/* A bounded reader over the module bytes; `ok` drops to 0 on the first read
 * past `end`, after which every read returns 0. */
typedef struct {
    const uint8_t* p;
    const uint8_t* end;
    int ok;
} reader_t;

static reader_t reader(const uint8_t* p, const uint8_t* end) {
    reader_t r = {p, end, p != 0 && end != 0 && p <= end};
    return r;
}

static uint8_t rd_byte(reader_t* r) {
    if (!r->ok || !r->p || r->p >= r->end) {
        r->ok = 0;
        return 0;
    }
    return *r->p++;
}

/* An unsigned LEB128 of at most 32 bits (spec 5.2.2). */
static uint32_t rd_u32(reader_t* r) {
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

/* A signed LEB128 of at most 32 bits (spec 5.2.2). */
static int32_t rd_s32(reader_t* r) {
    uint32_t value = 0;
    uint32_t shift = 0;
    uint8_t b = 0;
    for (uint32_t i = 0; i < 5u; ++i) {
        b = rd_byte(r);
        value |= (uint32_t)(b & 0x7Fu) << shift;
        shift += 7u;
        if ((b & 0x80u) == 0u) {
            if (shift < 32u && (b & 0x40u) != 0u) {
                value |= ~0u << shift;
            }
            return (int32_t)value;
        }
    }
    r->ok = 0;
    return 0;
}

/* A signed LEB128 of at most 64 bits, skipped. */
static void skip_s64(reader_t* r) {
    for (uint32_t i = 0; i < 10u; ++i) {
        if ((rd_byte(r) & 0x80u) == 0u) {
            return;
        }
    }
    r->ok = 0;
}

static const uint8_t* rd_bytes(reader_t* r, uint32_t len) {
    if (!r->ok || (uint64_t)len > (uint64_t)(r->end - r->p)) {
        r->ok = 0;
        return 0;
    }
    const uint8_t* at = r->p;
    r->p += len;
    return at;
}

static dylink_str_t rd_name(reader_t* r) {
    dylink_str_t s;
    s.len = rd_u32(r);
    s.bytes = rd_bytes(r, s.len);
    if (!s.bytes) {
        s.len = 0;
    }
    return s;
}

static int str_same(dylink_str_t a, dylink_str_t b) {
    if (a.len != b.len) {
        return 0;
    }
    for (uint32_t i = 0; i < a.len; ++i) {
        if (a.bytes[i] != b.bytes[i]) {
            return 0;
        }
    }
    return 1;
}

int dylink_str_eq(dylink_str_t a, const char* s) {
    uint32_t i = 0;
    for (; s[i] != '\0'; ++i) {
        if (i >= a.len || a.bytes[i] != (uint8_t)s[i]) {
            return 0;
        }
    }
    return i == a.len;
}

/* A limits record. Returns 0 or the profile error its flags call for. */
static int32_t rd_limits(reader_t* r, uint32_t* min, uint32_t* max, int* has_max) {
    uint8_t flags = rd_byte(r);
    *min = rd_u32(r);
    *has_max = (flags & LIMITS_HAS_MAX) != 0u;
    *max = *has_max ? rd_u32(r) : 0u;
    if (!r->ok) {
        return WASMOS_ERR_DL_BAD_FORMAT;
    }
    if ((flags & (LIMITS_SHARED | LIMITS_64)) != 0u || flags > 0x07u) {
        return WASMOS_ERR_DL_UNSUPPORTED;
    }
    return 0;
}

/* A constant expression (spec 5.4.9) as profile modules write them: i32.const,
 * i64.const or global.get, then end. Sets *is_i32_const and *value for an
 * i32.const. Returns 0 or an error. */
static int32_t rd_const_expr(reader_t* r, int* is_i32_const, int32_t* value) {
    *is_i32_const = 0;
    *value = 0;
    uint8_t op = rd_byte(r);
    switch (op) {
    case OP_I32_CONST:
        *value = rd_s32(r);
        *is_i32_const = 1;
        break;
    case OP_I64_CONST:
        skip_s64(r);
        break;
    case OP_GLOBAL_GET:
        (void)rd_u32(r);
        break;
    default:
        return r->ok ? WASMOS_ERR_DL_UNSUPPORTED : WASMOS_ERR_DL_BAD_FORMAT;
    }
    if (rd_byte(r) != OP_END || !r->ok) {
        return r->ok ? WASMOS_ERR_DL_UNSUPPORTED : WASMOS_ERR_DL_BAD_FORMAT;
    }
    return 0;
}

static int32_t parse_dylink(dylink_module_t* m, reader_t* s) {
    m->has_dylink = 1;
    while (s->ok && s->p < s->end) {
        uint8_t type = rd_byte(s);
        uint32_t len = rd_u32(s);
        const uint8_t* body = rd_bytes(s, len);
        if (!body) {
            return WASMOS_ERR_DL_BAD_FORMAT;
        }
        reader_t b = reader(body, body + len);
        if (type == DYLINK_MEM_INFO) {
            m->mem_size = rd_u32(&b);
            m->mem_align_log2 = rd_u32(&b);
            m->table_size = rd_u32(&b);
            m->table_align_log2 = rd_u32(&b);
            if (!b.ok || m->mem_align_log2 > 31u || m->table_align_log2 > 31u) {
                return WASMOS_ERR_DL_BAD_FORMAT;
            }
        } else if (type == DYLINK_NEEDED) {
            m->needed_count = rd_u32(&b);
            m->needed = b.p;
            m->needed_end = b.end;
            for (uint32_t i = 0; i < m->needed_count && b.ok; ++i) {
                (void)rd_name(&b);
            }
        } else if (type == DYLINK_IMPORT_INFO) {
            m->import_info_count = rd_u32(&b);
            m->import_info = b.p;
            m->import_info_end = b.end;
            for (uint32_t i = 0; i < m->import_info_count && b.ok; ++i) {
                (void)rd_name(&b);
                (void)rd_name(&b);
                (void)rd_u32(&b);
            }
        }
        /* Other subsections (EXPORT_INFO, RUNTIME_PATH) carry nothing the
         * profile uses. */
        if (!b.ok) {
            return WASMOS_ERR_DL_BAD_FORMAT;
        }
    }
    return s->ok ? 0 : WASMOS_ERR_DL_BAD_FORMAT;
}

static int is_tls_name(dylink_str_t name) {
    return dylink_str_eq(name, "__tls_base") || dylink_str_eq(name, "__tls_size") ||
           dylink_str_eq(name, "__tls_align");
}

static int32_t parse_imports(dylink_module_t* m, reader_t* s) {
    m->import_count = rd_u32(s);
    m->imports = s->p;
    m->imports_end = s->end;
    for (uint32_t i = 0; i < m->import_count && s->ok; ++i) {
        (void)rd_name(s);
        dylink_str_t name = rd_name(s);
        uint8_t kind = rd_byte(s);
        if (!s->ok) {
            break;
        }
        if (is_tls_name(name)) {
            return WASMOS_ERR_DL_UNSUPPORTED;
        }
        int32_t rc = 0;
        uint32_t min = 0;
        uint32_t max = 0;
        int has_max = 0;
        switch (kind) {
        case DYLINK_KIND_FUNC:
            (void)rd_u32(s);
            m->func_import_count++;
            break;
        case DYLINK_KIND_TABLE:
            if (rd_byte(s) != REFTYPE_FUNCREF && s->ok) {
                return WASMOS_ERR_DL_UNSUPPORTED;
            }
            rc = rd_limits(s, &min, &max, &has_max);
            if (rc != 0) {
                return rc;
            }
            if (m->imports_table) {
                return WASMOS_ERR_DL_UNSUPPORTED;
            }
            m->imports_table = 1;
            m->table_min = min;
            break;
        case DYLINK_KIND_MEMORY:
            rc = rd_limits(s, &min, &max, &has_max);
            if (rc != 0) {
                return rc;
            }
            if (m->imports_memory) {
                return WASMOS_ERR_DL_UNSUPPORTED;
            }
            m->imports_memory = 1;
            m->memory_min_pages = min;
            m->memory_max_pages = max;
            m->memory_has_max = has_max;
            break;
        case DYLINK_KIND_GLOBAL:
            (void)rd_byte(s);
            if (rd_byte(s) > 1u && s->ok) {
                return WASMOS_ERR_DL_BAD_FORMAT;
            }
            m->global_import_count++;
            break;
        default:
            /* Tag imports (exception handling) are outside the profile. */
            return WASMOS_ERR_DL_UNSUPPORTED;
        }
    }
    return s->ok ? 0 : WASMOS_ERR_DL_BAD_FORMAT;
}

static int32_t parse_table(dylink_module_t* m, reader_t* s) {
    uint32_t count = rd_u32(s);
    if (count == 0u) {
        return s->ok ? 0 : WASMOS_ERR_DL_BAD_FORMAT;
    }
    if (count > 1u || m->imports_table) {
        return WASMOS_ERR_DL_UNSUPPORTED;
    }
    if (rd_byte(s) != REFTYPE_FUNCREF) {
        return s->ok ? WASMOS_ERR_DL_UNSUPPORTED : WASMOS_ERR_DL_BAD_FORMAT;
    }
    uint32_t max = 0;
    int has_max = 0;
    int32_t rc = rd_limits(s, &m->table_min, &max, &has_max);
    if (rc != 0) {
        return rc;
    }
    m->defines_table = 1;
    return 0;
}

static int32_t parse_memory(dylink_module_t* m, reader_t* s) {
    uint32_t count = rd_u32(s);
    if (count == 0u) {
        return s->ok ? 0 : WASMOS_ERR_DL_BAD_FORMAT;
    }
    if (count > 1u || m->imports_memory) {
        return WASMOS_ERR_DL_UNSUPPORTED;
    }
    int32_t rc = rd_limits(s, &m->memory_min_pages, &m->memory_max_pages, &m->memory_has_max);
    if (rc != 0) {
        return rc;
    }
    m->defines_memory = 1;
    return 0;
}

static int32_t parse_exports(dylink_module_t* m, reader_t* s) {
    m->export_count = rd_u32(s);
    m->exports = s->p;
    m->exports_end = s->end;
    for (uint32_t i = 0; i < m->export_count && s->ok; ++i) {
        dylink_str_t name = rd_name(s);
        (void)rd_byte(s);
        (void)rd_u32(s);
        if (s->ok && is_tls_name(name)) {
            return WASMOS_ERR_DL_UNSUPPORTED;
        }
    }
    return s->ok ? 0 : WASMOS_ERR_DL_BAD_FORMAT;
}

/* Element segments: flag 0 only (an active segment on table 0 with a
 * constant-expression offset and a vector of function indices). */
static int32_t check_elements(reader_t* s) {
    uint32_t count = rd_u32(s);
    for (uint32_t i = 0; i < count && s->ok; ++i) {
        if (rd_u32(s) != 0u) {
            return s->ok ? WASMOS_ERR_DL_UNSUPPORTED : WASMOS_ERR_DL_BAD_FORMAT;
        }
        int is_const = 0;
        int32_t value = 0;
        int32_t rc = rd_const_expr(s, &is_const, &value);
        if (rc != 0) {
            return rc;
        }
        uint32_t funcs = rd_u32(s);
        for (uint32_t f = 0; f < funcs && s->ok; ++f) {
            (void)rd_u32(s);
        }
    }
    return s->ok ? 0 : WASMOS_ERR_DL_BAD_FORMAT;
}

/* Data segments: flag 0 only (active, memory 0). */
static int32_t check_data(reader_t* s) {
    uint32_t count = rd_u32(s);
    for (uint32_t i = 0; i < count && s->ok; ++i) {
        if (rd_u32(s) != 0u) {
            return s->ok ? WASMOS_ERR_DL_UNSUPPORTED : WASMOS_ERR_DL_BAD_FORMAT;
        }
        int is_const = 0;
        int32_t value = 0;
        int32_t rc = rd_const_expr(s, &is_const, &value);
        if (rc != 0) {
            return rc;
        }
        uint32_t len = rd_u32(s);
        (void)rd_bytes(s, len);
    }
    return s->ok ? 0 : WASMOS_ERR_DL_BAD_FORMAT;
}

int32_t dylink_module_parse(const uint8_t* wasm, uint32_t size, dylink_module_t* out) {
    static const uint8_t k_header[8] = {0x00u, 0x61u, 0x73u, 0x6Du, 0x01u, 0x00u, 0x00u, 0x00u};
    if (!out) {
        return WASMOS_ERR_DL_BAD_FORMAT;
    }
    uint8_t* raw = (uint8_t*)out;
    for (uint32_t i = 0; i < (uint32_t)sizeof(*out); ++i) {
        raw[i] = 0;
    }
    if (!wasm || size < sizeof(k_header)) {
        return WASMOS_ERR_DL_BAD_FORMAT;
    }
    for (uint32_t i = 0; i < sizeof(k_header); ++i) {
        if (wasm[i] != k_header[i]) {
            return WASMOS_ERR_DL_BAD_FORMAT;
        }
    }
    out->wasm = wasm;
    out->size = size;
    reader_t r = reader(wasm + sizeof(k_header), wasm + size);
    while (r.ok && r.p < r.end) {
        uint8_t id = rd_byte(&r);
        uint32_t section_size = rd_u32(&r);
        const uint8_t* body = rd_bytes(&r, section_size);
        if (!body) {
            return WASMOS_ERR_DL_BAD_FORMAT;
        }
        reader_t s = reader(body, body + section_size);
        int32_t rc = 0;
        switch (id) {
        case SEC_CUSTOM: {
            dylink_str_t name = rd_name(&s);
            if (!s.ok) {
                return WASMOS_ERR_DL_BAD_FORMAT;
            }
            if (dylink_str_eq(name, "dylink.0")) {
                if (out->has_dylink) {
                    return WASMOS_ERR_DL_BAD_FORMAT;
                }
                rc = parse_dylink(out, &s);
            }
            break;
        }
        case SEC_TYPE:
            out->type_count = rd_u32(&s);
            out->types = s.p;
            out->types_end = s.end;
            rc = s.ok ? 0 : WASMOS_ERR_DL_BAD_FORMAT;
            break;
        case SEC_IMPORT:
            rc = parse_imports(out, &s);
            break;
        case SEC_FUNCTION:
            out->function_count = rd_u32(&s);
            out->functions = s.p;
            out->functions_end = s.end;
            rc = s.ok ? 0 : WASMOS_ERR_DL_BAD_FORMAT;
            break;
        case SEC_TABLE:
            rc = parse_table(out, &s);
            break;
        case SEC_MEMORY:
            rc = parse_memory(out, &s);
            break;
        case SEC_GLOBAL:
            out->global_count = rd_u32(&s);
            out->globals = s.p;
            out->globals_end = s.end;
            rc = s.ok ? 0 : WASMOS_ERR_DL_BAD_FORMAT;
            break;
        case SEC_EXPORT:
            rc = parse_exports(out, &s);
            break;
        case SEC_START:
            out->start_func = rd_u32(&s);
            out->has_start = 1;
            rc = s.ok ? 0 : WASMOS_ERR_DL_BAD_FORMAT;
            break;
        case SEC_ELEMENT:
            rc = check_elements(&s);
            break;
        case SEC_DATA:
            out->datas = s.p;
            out->datas_end = s.end;
            rc = check_data(&s);
            break;
        case SEC_CODE:
        case SEC_DATACOUNT:
        case SEC_TAG:
            break;
        default:
            rc = WASMOS_ERR_DL_BAD_FORMAT;
            break;
        }
        if (rc != 0) {
            return rc;
        }
    }
    return r.ok ? 0 : WASMOS_ERR_DL_BAD_FORMAT;
}

int dylink_needed_next(const dylink_module_t* m, dylink_iter_t* it, dylink_str_t* out) {
    if (!m || !it || !out || it->entry >= m->needed_count) {
        return 0;
    }
    reader_t r = reader(m->needed + it->offset, m->needed_end);
    *out = rd_name(&r);
    if (!r.ok) {
        return 0;
    }
    it->offset = (uint32_t)(r.p - m->needed);
    it->entry++;
    return 1;
}

/* IMPORT_INFO names a symbol by the module of its function import, `env`, also
 * when the symbol is imported as a GOT.mem or GOT.func entry (what wasm-ld
 * writes for a weak undefined symbol whose address is taken). */
static int import_is_weak(const dylink_module_t* m, dylink_str_t module, dylink_str_t name) {
    if (dylink_str_eq(module, "GOT.mem") || dylink_str_eq(module, "GOT.func")) {
        module.bytes = (const uint8_t*)"env";
        module.len = 3;
    }
    reader_t r = reader(m->import_info, m->import_info_end);
    for (uint32_t i = 0; i < m->import_info_count && r.ok; ++i) {
        dylink_str_t mod = rd_name(&r);
        dylink_str_t field = rd_name(&r);
        uint32_t flags = rd_u32(&r);
        if (r.ok && str_same(mod, module) && str_same(field, name)) {
            return (flags & DYLINK_SYMBOL_BINDING_WEAK) != 0u;
        }
    }
    return 0;
}

int dylink_import_next(const dylink_module_t* m, dylink_iter_t* it, dylink_import_t* out) {
    if (!m || !it || !out || it->entry >= m->import_count) {
        return 0;
    }
    reader_t r = reader(m->imports + it->offset, m->imports_end);
    dylink_import_t imp = {0};
    imp.module = rd_name(&r);
    imp.name = rd_name(&r);
    imp.kind = rd_byte(&r);
    uint32_t min = 0;
    uint32_t max = 0;
    int has_max = 0;
    switch (imp.kind) {
    case DYLINK_KIND_FUNC:
        imp.type_index = rd_u32(&r);
        imp.index = it->funcs++;
        break;
    case DYLINK_KIND_TABLE:
        (void)rd_byte(&r);
        (void)rd_limits(&r, &min, &max, &has_max);
        break;
    case DYLINK_KIND_MEMORY:
        (void)rd_limits(&r, &min, &max, &has_max);
        break;
    case DYLINK_KIND_GLOBAL:
        imp.valtype = rd_byte(&r);
        imp.mutable_ = rd_byte(&r);
        imp.index = it->globals++;
        break;
    default:
        return 0;
    }
    if (!r.ok) {
        return 0;
    }
    imp.weak = import_is_weak(m, imp.module, imp.name);
    it->offset = (uint32_t)(r.p - m->imports);
    it->entry++;
    *out = imp;
    return 1;
}

int dylink_find_export(const dylink_module_t* m, dylink_str_t name, uint8_t kind,
                       dylink_export_t* out) {
    if (!m || !out) {
        return 0;
    }
    reader_t r = reader(m->exports, m->exports_end);
    for (uint32_t i = 0; i < m->export_count && r.ok; ++i) {
        dylink_export_t e;
        e.name = rd_name(&r);
        e.kind = rd_byte(&r);
        e.index = rd_u32(&r);
        if (r.ok && e.kind == kind && str_same(e.name, name)) {
            *out = e;
            return 1;
        }
    }
    return 0;
}

int dylink_type_signature(const dylink_module_t* m, uint32_t type_index, dylink_str_t* out) {
    if (!m || !out || type_index >= m->type_count) {
        return 0;
    }
    reader_t r = reader(m->types, m->types_end);
    for (uint32_t i = 0; i <= type_index && r.ok; ++i) {
        if (rd_byte(&r) != 0x60u) {
            return 0;
        }
        const uint8_t* start = r.p;
        uint32_t params = rd_u32(&r);
        (void)rd_bytes(&r, params);
        uint32_t results = rd_u32(&r);
        (void)rd_bytes(&r, results);
        if (r.ok && i == type_index) {
            out->bytes = start;
            out->len = (uint32_t)(r.p - start);
            return 1;
        }
    }
    return 0;
}

int dylink_func_type_index(const dylink_module_t* m, uint32_t func_index, uint32_t* out) {
    if (!m || !out) {
        return 0;
    }
    if (func_index < m->func_import_count) {
        dylink_iter_t it = {0};
        dylink_import_t imp;
        while (dylink_import_next(m, &it, &imp)) {
            if (imp.kind == DYLINK_KIND_FUNC && imp.index == func_index) {
                *out = imp.type_index;
                return 1;
            }
        }
        return 0;
    }
    uint32_t defined = func_index - m->func_import_count;
    if (defined >= m->function_count) {
        return 0;
    }
    reader_t r = reader(m->functions, m->functions_end);
    uint32_t type = 0;
    for (uint32_t i = 0; i <= defined && r.ok; ++i) {
        type = rd_u32(&r);
    }
    if (!r.ok) {
        return 0;
    }
    *out = type;
    return 1;
}

int dylink_global_info(const dylink_module_t* m, uint32_t global_index, uint8_t* valtype,
                       int* has_const, int32_t* value) {
    if (!m || !valtype || !has_const || !value) {
        return 0;
    }
    *has_const = 0;
    *value = 0;
    if (global_index < m->global_import_count) {
        dylink_iter_t it = {0};
        dylink_import_t imp;
        while (dylink_import_next(m, &it, &imp)) {
            if (imp.kind == DYLINK_KIND_GLOBAL && imp.index == global_index) {
                *valtype = imp.valtype;
                return 1;
            }
        }
        return 0;
    }
    uint32_t defined = global_index - m->global_import_count;
    if (defined >= m->global_count) {
        return 0;
    }
    reader_t r = reader(m->globals, m->globals_end);
    for (uint32_t i = 0; i <= defined && r.ok; ++i) {
        uint8_t type = rd_byte(&r);
        (void)rd_byte(&r);
        int is_const = 0;
        int32_t v = 0;
        if (rd_const_expr(&r, &is_const, &v) != 0) {
            return 0;
        }
        if (i == defined) {
            *valtype = type;
            *has_const = is_const;
            *value = v;
            return 1;
        }
    }
    return 0;
}

/* --- Link-set planning ---------------------------------------------------- */

int dylink_main_is_fixed(const dylink_member_t* members) {
    return members && members[0].module && members[0].module->defines_memory;
}

/* Whether every data segment of `m` lies in its data block: an offset of
 * `global.get` of its env.__memory_base import, and an end within its MEM_INFO
 * size. Runs after dylink_module_parse, which checked the segments' framing. */
static int data_in_block(const dylink_module_t* m) {
    if (!m->datas) {
        return 1;
    }
    uint32_t base_global = UINT32_MAX;
    dylink_iter_t it = {0};
    dylink_import_t imp;
    while (dylink_import_next(m, &it, &imp)) {
        if (imp.kind == DYLINK_KIND_GLOBAL && dylink_str_eq(imp.module, "env") &&
            dylink_str_eq(imp.name, "__memory_base")) {
            base_global = imp.index;
        }
    }
    reader_t r = reader(m->datas, m->datas_end);
    uint32_t count = rd_u32(&r);
    if (count != 0u && base_global == UINT32_MAX) {
        return 0;
    }
    for (uint32_t i = 0; i < count && r.ok; ++i) {
        (void)rd_u32(&r);
        if (rd_byte(&r) != OP_GLOBAL_GET || rd_u32(&r) != base_global || rd_byte(&r) != OP_END) {
            return 0;
        }
        uint32_t len = rd_u32(&r);
        if (len > m->mem_size || !rd_bytes(&r, len)) {
            return 0;
        }
    }
    return r.ok;
}

int32_t dylink_check_roles(const dylink_member_t* members, uint32_t count) {
    if (!members || count == 0u) {
        return WASMOS_ERR_DL_UNSUPPORTED;
    }
    for (uint32_t i = 0; i < count; ++i) {
        const dylink_module_t* m = members[i].module;
        if (!m) {
            return WASMOS_ERR_DL_UNSUPPORTED;
        }
        if (i == 0u && m->defines_memory) {
            /* A fixed-layout main module owns the link set's memory and table. */
            if (!m->defines_table) {
                return WASMOS_ERR_DL_UNSUPPORTED;
            }
            continue;
        }
        if (!m->has_dylink || !m->imports_memory || m->defines_memory || m->defines_table) {
            return WASMOS_ERR_DL_UNSUPPORTED;
        }
        if (!data_in_block(m)) {
            return WASMOS_ERR_DL_DATA_SEGMENT;
        }
    }
    return 0;
}

/* `value` rounded up to a multiple of 2^log2, in 64 bits so nothing wraps. */
static uint64_t align_up(uint64_t value, uint32_t log2) {
    uint64_t a = (uint64_t)1u << log2;
    return (value + a - 1u) & ~(a - 1u);
}

int32_t dylink_plan_layout(dylink_member_t* members, uint32_t count, const dylink_layout_in_t* in,
                           dylink_layout_out_t* out) {
    if (!members || count == 0u || !in || !out) {
        return WASMOS_ERR_DL_LAYOUT;
    }
    /* The wasm C ABI keeps the stack pointer 16-byte aligned (tool-conventions
     * BasicCABI.md). */
    const uint32_t stack_align_log2 = 4u;
    int fixed = dylink_main_is_fixed(members);
    uint64_t cur = in->memory_start;
    for (uint32_t i = 0; i < count; ++i) {
        dylink_member_t* mem = &members[i];
        const dylink_module_t* m = mem->module;
        if (i == 0u && fixed) {
            mem->memory_base = 0;
            mem->table_base = 0;
            mem->stack_low = 0;
            mem->stack_high = 0;
            continue;
        }
        uint64_t stack_low = 0;
        uint64_t stack_high = 0;
        if (i == 0u && mem->stack_size != 0u) {
            /* A position-independent main module: its shadow stack below its
             * data, so an overflow runs into the guard rather than its data. */
            stack_low = align_up(cur, stack_align_log2);
            stack_high = align_up(stack_low + mem->stack_size, stack_align_log2);
            cur = stack_high;
        }
        uint64_t base = align_up(cur, m->mem_align_log2);
        cur = base + m->mem_size;
        if (i != 0u && mem->stack_size != 0u) {
            stack_low = align_up(cur, stack_align_log2);
            stack_high = align_up(stack_low + mem->stack_size, stack_align_log2);
            cur = stack_high;
        }
        if (cur > (uint64_t)in->memory_limit) {
            return WASMOS_ERR_DL_LAYOUT;
        }
        mem->memory_base = (uint32_t)base;
        mem->stack_low = (uint32_t)stack_low;
        mem->stack_high = (uint32_t)stack_high;
    }
    uint64_t end = align_up(cur, stack_align_log2);
    if (end > (uint64_t)in->memory_limit) {
        return WASMOS_ERR_DL_LAYOUT;
    }

    uint64_t slot = in->table_start;
    for (uint32_t i = 0; i < count; ++i) {
        if (i == 0u && fixed) {
            continue;
        }
        const dylink_module_t* m = members[i].module;
        slot = align_up(slot, m->table_align_log2);
        members[i].table_base = (uint32_t)slot;
        slot += m->table_size;
        if (slot > 0xFFFFFFFFull) {
            return WASMOS_ERR_DL_LAYOUT;
        }
    }
    uint64_t got_base = slot;
    slot += in->got_func_slots;
    if (slot > 0xFFFFFFFFull) {
        return WASMOS_ERR_DL_LAYOUT;
    }
    out->memory_end = (uint32_t)end;
    out->got_func_base = (uint32_t)got_base;
    out->table_size = (uint32_t)slot;
    return 0;
}

int32_t dylink_block_need(const dylink_member_t* member, uint32_t* size, uint32_t* align) {
    if (!member || !member->module || !size || !align) {
        return WASMOS_ERR_DL_LAYOUT;
    }
    const uint32_t stack_align_log2 = 4u;
    const dylink_module_t* m = member->module;
    uint64_t need = member->stack_size != 0u ? align_up(m->mem_size, stack_align_log2) +
                                                   align_up(member->stack_size, stack_align_log2)
                                             : m->mem_size;
    if (need > 0xFFFFFFFFull || m->mem_align_log2 > 31u) {
        return WASMOS_ERR_DL_LAYOUT;
    }
    uint32_t log2 = m->mem_align_log2 > stack_align_log2 ? m->mem_align_log2 : stack_align_log2;
    *size = (uint32_t)need;
    *align = 1u << log2;
    return 0;
}

int32_t dylink_plan_append(dylink_member_t* member, uint32_t base, uint32_t size,
                           uint32_t table_start, uint32_t* table_end) {
    uint32_t need = 0;
    uint32_t align = 0;
    int32_t rc = dylink_block_need(member, &need, &align);
    if (rc != 0) {
        return rc;
    }
    if (!table_end || base == 0u || (base & (align - 1u)) != 0u || size < need ||
        (uint64_t)base + need > 0xFFFFFFFFull) {
        return WASMOS_ERR_DL_BAD_REQUEST;
    }
    const dylink_module_t* m = member->module;
    uint64_t slot = align_up(table_start, m->table_align_log2);
    uint64_t end = slot + m->table_size;
    if (end > 0xFFFFFFFFull) {
        return WASMOS_ERR_DL_LAYOUT;
    }
    member->memory_base = base;
    member->stack_low = 0;
    member->stack_high = 0;
    if (member->stack_size != 0u) {
        member->stack_low = base + (uint32_t)align_up(m->mem_size, 4u);
        member->stack_high = member->stack_low + (uint32_t)align_up(member->stack_size, 4u);
    }
    member->table_base = (uint32_t)slot;
    *table_end = (uint32_t)end;
    return 0;
}

uint32_t dylink_count_got_func(const dylink_member_t* members, uint32_t count) {
    uint32_t n = 0;
    for (uint32_t i = 0; members && i < count; ++i) {
        dylink_iter_t it = {0};
        dylink_import_t imp;
        while (dylink_import_next(members[i].module, &it, &imp)) {
            if (imp.kind == DYLINK_KIND_GLOBAL && dylink_str_eq(imp.module, "GOT.func")) {
                n++;
            }
        }
    }
    return n;
}

int32_t dylink_find_member(const dylink_member_t* members, uint32_t count, dylink_str_t name) {
    if (!members || name.len == 0u) {
        return -1;
    }
    for (uint32_t i = 0; i < count; ++i) {
        if (str_same(members[i].soname, name)) {
            return (int32_t)i;
        }
    }
    return -1;
}

typedef struct {
    dylink_member_t* members;
    uint32_t count;
    uint32_t* order;
    uint32_t emitted;
    uint32_t visits;
    uint32_t stack_top; /* member index + 1 of the SCC stack's top, 0 = empty */
    int32_t status;
} tarjan_t;

/* Tarjan's strongly-connected-components algorithm over the NEEDED graph. It
 * completes a component only after every component reachable from it, so
 * components are emitted dependencies first. Recursion depth is at most the
 * number of members. */
static void tarjan_visit(tarjan_t* t, uint32_t v) {
    dylink_member_t* mv = &t->members[v];
    mv->tarjan_index = ++t->visits;
    mv->tarjan_low = mv->tarjan_index;
    mv->tarjan_below = t->stack_top;
    mv->tarjan_on_stack = 1;
    t->stack_top = v + 1u;

    dylink_iter_t it = {0};
    dylink_str_t name;
    while (t->status == 0 && dylink_needed_next(mv->module, &it, &name)) {
        int32_t w = dylink_find_member(t->members, t->count, name);
        if (w < 0) {
            t->status = WASMOS_ERR_DL_NOT_FOUND;
            return;
        }
        dylink_member_t* mw = &t->members[w];
        if (mw->tarjan_index == 0u) {
            tarjan_visit(t, (uint32_t)w);
            if (mw->tarjan_low < mv->tarjan_low) {
                mv->tarjan_low = mw->tarjan_low;
            }
        } else if (mw->tarjan_on_stack && mw->tarjan_index < mv->tarjan_low) {
            mv->tarjan_low = mw->tarjan_index;
        }
    }
    if (t->status != 0 || mv->tarjan_low != mv->tarjan_index) {
        return;
    }
    /* v roots a component: pop it, then put its members in load order. */
    uint32_t first = t->emitted;
    uint32_t top;
    do {
        top = t->stack_top - 1u;
        t->members[top].tarjan_on_stack = 0;
        t->stack_top = t->members[top].tarjan_below;
        t->order[t->emitted++] = top;
    } while (top != v);
    for (uint32_t i = first + 1u; i < t->emitted; ++i) {
        uint32_t key = t->order[i];
        uint32_t j = i;
        while (j > first && t->order[j - 1u] > key) {
            t->order[j] = t->order[j - 1u];
            --j;
        }
        t->order[j] = key;
    }
}

int32_t dylink_plan_init_order(dylink_member_t* members, uint32_t count, uint32_t* order) {
    if (!members || !order || count == 0u) {
        return WASMOS_ERR_DL_NOT_FOUND;
    }
    for (uint32_t i = 0; i < count; ++i) {
        members[i].tarjan_index = 0;
        members[i].tarjan_low = 0;
        members[i].tarjan_below = 0;
        members[i].tarjan_on_stack = 0;
    }
    tarjan_t t = {members, count, order, 0, 0, 0, 0};
    for (uint32_t i = 0; i < count && t.status == 0; ++i) {
        if (members[i].tarjan_index == 0u) {
            tarjan_visit(&t, i);
        }
    }
    return t.status;
}

/* --- Symbol resolution ---------------------------------------------------- */

static void bind_value(dylink_binding_t* out, int32_t value) {
    out->kind = DYLINK_BIND_VALUE;
    out->value = value;
}

/* The first member in load order exporting a data symbol `name`: an
 * immutable i32 global whose initialiser is the symbol's module-relative
 * address. */
static int find_data(const dylink_member_t* members, uint32_t count, dylink_str_t name,
                     int32_t* address) {
    for (uint32_t i = 0; i < count; ++i) {
        dylink_export_t e;
        if (!dylink_find_export(members[i].module, name, DYLINK_KIND_GLOBAL, &e)) {
            continue;
        }
        uint8_t valtype = 0;
        int has_const = 0;
        int32_t value = 0;
        if (dylink_global_info(members[i].module, e.index, &valtype, &has_const, &value) &&
            valtype == VALTYPE_I32 && has_const) {
            *address = (int32_t)((uint32_t)value + members[i].memory_base);
            return 1;
        }
    }
    return 0;
}

/* The first member in load order exporting a function `name`. */
static int find_func(const dylink_member_t* members, uint32_t count, dylink_str_t name,
                     uint32_t* member, uint32_t* index) {
    for (uint32_t i = 0; i < count; ++i) {
        dylink_export_t e;
        if (dylink_find_export(members[i].module, name, DYLINK_KIND_FUNC, &e)) {
            *member = i;
            *index = e.index;
            return 1;
        }
    }
    return 0;
}

uint32_t dylink_scope(const dylink_member_t* members, uint32_t count, uint32_t start,
                      uint32_t* scope) {
    if (!members || !scope || start >= count) {
        return 0;
    }
    if (start == 0u) {
        for (uint32_t i = 0; i < count; ++i) {
            scope[i] = i;
        }
        return count;
    }
    /* Breadth-first: `scope` is the queue, [head, n) the members whose NEEDED
     * lists are still to be read. */
    uint32_t n = 0;
    scope[n++] = start;
    for (uint32_t head = 0; head < n; ++head) {
        dylink_iter_t it = {0};
        dylink_str_t name;
        while (dylink_needed_next(members[scope[head]].module, &it, &name)) {
            int32_t found = dylink_find_member(members, count, name);
            if (found < 0) {
                continue;
            }
            int seen = 0;
            for (uint32_t k = 0; k < n && !seen; ++k) {
                seen = scope[k] == (uint32_t)found;
            }
            if (!seen && n < count) {
                scope[n++] = (uint32_t)found;
            }
        }
    }
    return n;
}

int dylink_find_symbol(const dylink_member_t* members, const uint32_t* scope, uint32_t scope_count,
                       dylink_str_t name, dylink_symbol_t* out) {
    for (uint32_t k = 0; members && scope && out && k < scope_count; ++k) {
        dylink_member_t one = members[scope[k]];
        uint32_t index = 0;
        uint32_t member = 0;
        int32_t address = 0;
        if (find_func(&one, 1u, name, &member, &index)) {
            out->is_func = 1;
            out->member = scope[k];
            out->index = index;
            out->address = 0;
            return 1;
        }
        if (find_data(&one, 1u, name, &address)) {
            out->is_func = 0;
            out->member = scope[k];
            out->index = 0;
            out->address = (uint32_t)address;
            return 1;
        }
    }
    return 0;
}

int32_t dylink_resolve(const dylink_member_t* members, uint32_t count, uint32_t importer,
                       const dylink_import_t* imp, uint32_t heap_base, uint32_t heap_end,
                       dylink_host_known_fn host_known, dylink_binding_t* out) {
    if (!members || importer >= count || !imp || !out) {
        return WASMOS_ERR_DL_UNRESOLVED;
    }
    dylink_binding_t b = {.kind = DYLINK_BIND_VALUE};
    const dylink_member_t* self = &members[importer];
    int env = dylink_str_eq(imp->module, "env");

    switch (imp->kind) {
    case DYLINK_KIND_MEMORY:
        if (!env || !dylink_str_eq(imp->name, "memory")) {
            return WASMOS_ERR_DL_UNSUPPORTED;
        }
        b.kind = DYLINK_BIND_LINK_MEMORY;
        break;
    case DYLINK_KIND_TABLE:
        if (!env || !dylink_str_eq(imp->name, "__indirect_function_table")) {
            return WASMOS_ERR_DL_UNSUPPORTED;
        }
        b.kind = DYLINK_BIND_LINK_TABLE;
        break;
    case DYLINK_KIND_GLOBAL:
        if (imp->valtype != VALTYPE_I32) {
            return WASMOS_ERR_DL_SIGNATURE;
        }
        if (env && dylink_str_eq(imp->name, "__memory_base")) {
            bind_value(&b, (int32_t)self->memory_base);
        } else if (env && dylink_str_eq(imp->name, "__table_base")) {
            bind_value(&b, (int32_t)self->table_base);
        } else if (env && dylink_str_eq(imp->name, "__stack_pointer")) {
            bind_value(&b, (int32_t)self->stack_high);
        } else if (dylink_str_eq(imp->module, "GOT.mem")) {
            int32_t address = 0;
            if (dylink_str_eq(imp->name, "__heap_base")) {
                bind_value(&b, (int32_t)heap_base);
            } else if (dylink_str_eq(imp->name, "__heap_end")) {
                bind_value(&b, (int32_t)heap_end);
            } else if (find_data(members, count, imp->name, &address)) {
                bind_value(&b, address);
            } else if (imp->weak) {
                bind_value(&b, 0);
            } else {
                return WASMOS_ERR_DL_UNRESOLVED;
            }
        } else if (dylink_str_eq(imp->module, "GOT.func")) {
            if (find_func(members, count, imp->name, &b.member, &b.index)) {
                bind_value(&b, 0);
                b.got_func = 1;
            } else if (imp->weak) {
                bind_value(&b, 0);
            } else {
                return WASMOS_ERR_DL_UNRESOLVED;
            }
        } else {
            return WASMOS_ERR_DL_UNSUPPORTED;
        }
        break;
    case DYLINK_KIND_FUNC: {
        uint32_t member = 0;
        uint32_t index = 0;
        if (dylink_str_eq(imp->module, DYLINK_NATIVE_MODULE)) {
            if (importer == 0u) {
                return WASMOS_ERR_DL_UNRESOLVED;
            }
            b.kind = DYLINK_BIND_NATIVE;
            b.member = importer;
        } else if (env && find_func(members, count, imp->name, &member, &index)) {
            dylink_str_t want;
            dylink_str_t have;
            uint32_t have_type = 0;
            if (!dylink_type_signature(self->module, imp->type_index, &want) ||
                !dylink_func_type_index(members[member].module, index, &have_type) ||
                !dylink_type_signature(members[member].module, have_type, &have) ||
                !str_same(want, have)) {
                return WASMOS_ERR_DL_SIGNATURE;
            }
            b.kind = DYLINK_BIND_FUNC;
            b.member = member;
            b.index = index;
        } else if (host_known &&
                   host_known(imp->module.bytes, imp->module.len, imp->name.bytes, imp->name.len)) {
            b.kind = DYLINK_BIND_HOST;
        } else if (imp->weak) {
            bind_value(&b, 0);
        } else {
            return WASMOS_ERR_DL_UNRESOLVED;
        }
        break;
    }
    default:
        return WASMOS_ERR_DL_UNSUPPORTED;
    }
    *out = b;
    return 0;
}
