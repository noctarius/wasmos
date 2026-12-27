/* warp_link_set.cpp - the host link-set loader of warp_link_set.hpp. */
#include "warp_link_set.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "src/core/common/BinaryModule.hpp"
#include "src/core/common/ILogger.hpp"
#include "src/core/common/SignatureType.hpp"
#include "src/core/common/Span.hpp"
#include "src/core/common/basedataoffsets.hpp"
#include "src/core/common/util.hpp"

extern "C" {
#include "wasmos_status.h"
}

namespace warp_link_set {

uint8_t* stack_fence() {
    uint8_t marker = 0;
    return reinterpret_cast<uint8_t*>(reinterpret_cast<uintptr_t>(&marker) -
                                      static_cast<uintptr_t>(256u * 1024u));
}

std::vector<uint8_t> read_file(const std::string& dir, const char* name) {
    std::ifstream input(dir + "/" + name, std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(input)),
                                std::istreambuf_iterator<char>());
}

namespace {

std::string str(dylink_str_t s) {
    return std::string(reinterpret_cast<const char*>(s.bytes), s.len);
}

const HostImport* g_host_imports = nullptr;
size_t g_host_import_count = 0;

const HostImport* find_host_import(const uint8_t* module, uint32_t module_len, const uint8_t* name,
                                   uint32_t name_len) {
    for (size_t i = 0; i < g_host_import_count; ++i) {
        const HostImport& h = g_host_imports[i];
        if (std::strlen(h.module) == module_len && std::memcmp(h.module, module, module_len) == 0 &&
            std::strlen(h.name) == name_len && std::memcmp(h.name, name, name_len) == 0) {
            return &h;
        }
    }
    return nullptr;
}

/* dylink_resolve's host-call lookup: the suite's host imports. */
int host_known(const uint8_t* module, uint32_t module_len, const uint8_t* name, uint32_t name_len) {
    return find_host_import(module, module_len, name, name_len) != nullptr;
}

/* --- Shared linear memory --------------------------------------------------
 * One shared memory object, mapped once per instance right behind that
 * instance's basedata. WARP allocates job memory through the realloc hook
 * installed with WasmModule::initEnvironment; the next allocation from NULL
 * after `g_pending` is armed is the instance's job memory and gets the window. */

struct Window {
    uint8_t* reserve = nullptr;
    size_t reserve_len = 0;
    uint8_t* job = nullptr; /* where WARP's job memory (basedata) starts */
    size_t cap = 0;         /* the most job memory the window holds */
};

std::vector<Window> g_windows;
std::vector<vb::WasmModule*> g_link_set;
Window* g_pending = nullptr;

void* hook_realloc(void* ptr, size_t size) {
    for (const Window& w : g_windows) {
        if (ptr == w.job) {
            return size <= w.cap ? ptr : nullptr;
        }
    }
    if (ptr == nullptr && g_pending != nullptr) {
        Window* w = g_pending;
        g_pending = nullptr;
        return size <= w->cap ? w->job : nullptr;
    }
    return std::realloc(ptr, size);
}

void hook_free(void* ptr) {
    for (const Window& w : g_windows) {
        if (ptr == w.job) {
            return; /* unmapped with the link set */
        }
    }
    std::free(ptr);
}

bool shared_memory_create(SharedMemory& m, size_t size) {
    char name[64];
    std::snprintf(name, sizeof(name), "/wasmos-dylink-%d", static_cast<int>(getpid()));
    m.fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (m.fd < 0) {
        return false;
    }
    shm_unlink(name);
    m.size = size;
    return ftruncate(m.fd, static_cast<off_t>(size)) == 0;
}

/* Maps a window for an instance whose basedata is `basedata` bytes: private
 * pages for the basedata, then the shared memory at the first host page
 * boundary after it. */
bool window_map(const SharedMemory& m, uint32_t basedata, Window& out) {
    size_t page = static_cast<size_t>(getpagesize());
    size_t head = (basedata + page - 1u) & ~(page - 1u);
    out.reserve_len = head + m.size;
    void* r = mmap(nullptr, out.reserve_len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (r == MAP_FAILED) {
        return false;
    }
    out.reserve = static_cast<uint8_t*>(r);
    uint8_t* linmem = out.reserve + head;
    if (mmap(linmem, m.size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, m.fd, 0) ==
        MAP_FAILED) {
        munmap(out.reserve, out.reserve_len);
        return false;
    }
    out.job = linmem - basedata;
    out.cap = basedata + m.size;
    return true;
}

/* --- Cross-instance calls ------------------------------------------------- */

struct Closure {
    vb::WasmModule* target = nullptr;
    std::string name;
};

constexpr int kThunks = 16;
Closure g_closures[kThunks];
int g_closures_used = 0;

/* A WARP V2 import (NativeSymbol::ImportFnVersion::V2): `params` and `results`
 * are 8-byte slots in signature order, which is the serialized-argument layout
 * the target's export wrapper reads. */
template <int N> void thunk(uint8_t const* params, uint8_t* results, void* ctx) {
    static_cast<void>(ctx);
    Closure& c = g_closures[N];
    c.target->callRawExportedFunctionByName(
        vb::Span<char const>(c.name.data(), c.name.size()), stack_fence(), params, results);
}

template <int... I> struct ThunkTable {
    static constexpr void (*fns[sizeof...(I)])(uint8_t const*, uint8_t*, void*) = {&thunk<I>...};
};
template <int... I>
constexpr void (*ThunkTable<I...>::fns[sizeof...(I)])(uint8_t const*, uint8_t*, void*);
using Thunks = ThunkTable<0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15>;

/* WARP's signature string ("(ii)i", SignatureType) for a wasm function type
 * encoding as dylink_type_signature returns it. */
std::string warp_signature(dylink_str_t type) {
    std::string out = "(";
    uint32_t i = 0;
    auto vec = [&](void) {
        uint32_t n = type.bytes[i++]; /* the fixtures' vectors are short */
        for (uint32_t k = 0; k < n; ++k) {
            switch (type.bytes[i++]) {
            case 0x7F:
                out += 'i';
                break;
            case 0x7E:
                out += 'I';
                break;
            case 0x7D:
                out += 'f';
                break;
            default:
                out += 'F';
                break;
            }
        }
    };
    vec();
    out += ')';
    vec();
    return out;
}

/* The instances of the loaded link set, whose largest own memory size is the
 * link set's (WasmModule::setSharedLinearMemory). */
uint32_t link_set_pages(void* ctx) {
    static_cast<void>(ctx);
    uint32_t pages = 0;
    for (vb::WasmModule* m : g_link_set) {
        uint32_t own = m->getLinearMemorySizeInPages();
        pages = own > pages ? own : pages;
    }
    return pages;
}

std::vector<GotSlot> g_got;

/* The slot of member/index's GOT.func entry, assigned from `base` on first use. */
uint32_t got_slot(uint32_t member, uint32_t index, const std::string& name, uint32_t base) {
    for (const GotSlot& g : g_got) {
        if (g.member == member && g.index == index) {
            return g.slot;
        }
    }
    g_got.push_back({member, index, name, base + static_cast<uint32_t>(g_got.size())});
    return g_got.back().slot;
}

bool imports_global(const dylink_module_t& m, const char* module, const char* name) {
    dylink_iter_t it = {};
    dylink_import_t imp;
    while (dylink_import_next(&m, &it, &imp)) {
        if (imp.kind == DYLINK_KIND_GLOBAL && dylink_str_eq(imp.module, module) &&
            dylink_str_eq(imp.name, name)) {
            return true;
        }
    }
    return false;
}

const char* keep(Member& m, std::string s) {
    m.names.push_back(std::move(s));
    return m.names.back().c_str();
}

/* The link-data offset of the value binding of import `module`.`name` in a
 * link-set member's compiled binary (Runtime::bindLinkSetValues reads the same
 * section, OPBVLB0-8), or UINT32_MAX when the binary binds none. */
uint32_t binding_slot(const vb::BinaryModule& binary, const char* module, const char* name) {
    uint8_t const* cursor = binary.getLinkSetBindingSectionEnd();
    uint32_t const entries = vb::readNextValue<uint32_t>(&cursor);
    for (uint32_t i = 0; i < entries; ++i) {
        uint32_t const module_len = vb::readNextValue<uint32_t>(&cursor);
        cursor -= vb::roundUpToPow2(module_len, 2u);
        char const* const entry_module = reinterpret_cast<char const*>(cursor);
        uint32_t const name_len = vb::readNextValue<uint32_t>(&cursor);
        cursor -= vb::roundUpToPow2(name_len, 2u);
        char const* const entry_name = reinterpret_cast<char const*>(cursor);
        uint32_t const kind_and_type = vb::readNextValue<uint32_t>(&cursor);
        static_cast<void>(vb::readNextValue<uint32_t>(&cursor)); /* source of a COPY */
        uint32_t const slot = vb::readNextValue<uint32_t>(&cursor);
        if (static_cast<LinkSetBinding>(kind_and_type & 0xFFu) == LinkSetBinding::IMPORTED_GLOBAL &&
            module_len == std::strlen(module) &&
            std::memcmp(entry_module, module, module_len) == 0 && name_len == std::strlen(name) &&
            std::memcmp(entry_name, name, name_len) == 0) {
            return slot;
        }
    }
    return UINT32_MAX;
}

/* The link-data offset of the mutable i32 global a link-set member's compiled
 * binary exports as `name` (the exported-globals section, OPBVEG0-2, which
 * Runtime::findExportedGlobalByName and ModuleGlobal read), or UINT32_MAX when
 * it exports none. */
uint32_t exported_global_slot(const vb::BinaryModule& binary, const char* name) {
    uint8_t const* cursor = binary.getExportedGlobalsSectionEnd();
    uint32_t const entries = vb::readNextValue<uint32_t>(&cursor);
    for (uint32_t i = 0; i < entries; ++i) {
        uint32_t const name_len = vb::readNextValue<uint32_t>(&cursor);
        cursor -= vb::roundUpToPow2(name_len, 2u);
        char const* const entry_name = reinterpret_cast<char const*>(cursor);
        cursor -= 2u; /* padding */
        vb::SignatureType const type = vb::readNextValue<vb::SignatureType>(&cursor);
        bool const in_link_data = vb::readNextValue<uint8_t>(&cursor) != 0u;
        if (!in_link_data) {
            cursor -= (type == vb::SignatureType::I32 || type == vb::SignatureType::F32) ? 4u : 8u;
            continue;
        }
        uint32_t const slot = vb::readNextValue<uint32_t>(&cursor);
        if (type == vb::SignatureType::I32 && name_len == std::strlen(name) &&
            std::memcmp(entry_name, name, name_len) == 0) {
            return slot;
        }
    }
    return UINT32_MAX;
}

/* The constant initial value of the global module `m` exports as `name`. */
bool export_const(const dylink_module_t& m, const char* name, int32_t& value) {
    dylink_str_t want = {reinterpret_cast<const uint8_t*>(name),
                         static_cast<uint32_t>(std::strlen(name))};
    dylink_export_t exp;
    uint8_t valtype = 0;
    int has_const = 0;
    return dylink_find_export(&m, want, DYLINK_KIND_GLOBAL, &exp) &&
           dylink_global_info(&m, exp.index, &valtype, &has_const, &value) && has_const;
}

/* The layout input and the heap of fixed-layout main module `mod`, as the
 * kernel's loader (warp_link_set_load) derives them (doc 41, "Memory
 * Layout"): the libraries go in its library region, from 1024 or the top of a
 * stack-first shadow stack (its exported __stack_pointer) up to its exported
 * __global_base; its table is the link set's, so library elements follow its
 * own; the heap starts at its exported __heap_base, or at the end of its
 * initial memory. Returns false when it exports no __global_base above
 * 1024. */
bool fixed_main_layout(const dylink_module_t& mod, dylink_layout_in_t& in, uint32_t& heap_base) {
    int32_t global_base = 0;
    if (!export_const(mod, "__global_base", global_base) || global_base <= 1024) {
        return false;
    }
    in.memory_limit = static_cast<uint32_t>(global_base);
    in.table_start = mod.table_min;
    int32_t stack_high = 0;
    if (export_const(mod, "__stack_pointer", stack_high) && stack_high > 1024 &&
        stack_high <= global_base) {
        in.memory_start = static_cast<uint32_t>(stack_high);
    }
    const uint32_t memory_end = mod.memory_min_pages * 65536u;
    int32_t main_heap = 0;
    heap_base = memory_end;
    if (export_const(mod, "__heap_base", main_heap) && main_heap >= global_base &&
        static_cast<uint32_t>(main_heap) <= memory_end) {
        heap_base = static_cast<uint32_t>(main_heap);
    }
    return true;
}

void table_put(SharedTable& t, uint32_t slot, const Member& m, uint32_t body_offset, uint32_t sig) {
    uint8_t* e = t.entry(slot);
    uint8_t* lin = m.wasm->getLinearMemoryRegion(0u, 0u);
    uint64_t code = reinterpret_cast<uint64_t>(m.wasm->getBinaryModuleStart() + body_offset);
    uint64_t lin_va = reinterpret_cast<uint64_t>(lin);
    uint64_t job_va = reinterpret_cast<uint64_t>(lin - m.basedata);
    std::memcpy(e + LinkSetTable::code, &code, 8);
    std::memcpy(e + LinkSetTable::linMem, &lin_va, 8);
    std::memcpy(e + LinkSetTable::jobMem, &job_va, 8);
    std::memcpy(e + LinkSetTable::sigId, &sig, 4);
}

uint32_t canonical_id(SharedTable& t, const dylink_module_t& m, uint32_t type_index) {
    dylink_str_t type;
    if (!dylink_type_signature(&m, type_index, &type)) {
        return 0;
    }
    std::string key = str(type);
    for (size_t i = 0; i < t.signatures.size(); ++i) {
        if (t.signatures[i] == key) {
            return static_cast<uint32_t>(i + 1u);
        }
    }
    t.signatures.push_back(key);
    return static_cast<uint32_t>(t.signatures.size());
}

/* Fills the table from every member's own elements and the GOT.func slots and
 * binds every member to it. Returns 0 or __LINE__. */
int table_bind(SharedTable& t, std::vector<Member>& set, uint32_t size) {
    t.words.assign(1u + (static_cast<size_t>(size) << LinkSetTable::entrySizeLog2) / 8u, 0u);
    std::memcpy(t.words.data(), &size, 4);
    std::vector<std::vector<uint32_t>> ids(set.size());
    for (size_t k = 0; k < set.size(); ++k) {
        for (uint32_t ti = 0; ti < set[k].module.type_count; ++ti) {
            ids[k].push_back(canonical_id(t, set[k].module, ti));
        }
    }
    for (size_t k = 0; k < set.size(); ++k) {
        Member& m = set[k];
        for (uint32_t i = 0; i < m.wasm->getTableSize(); ++i) {
            uint32_t body = 0;
            uint32_t sig = 0;
            if (!m.wasm->getTableElement(i, body, sig)) {
                continue;
            }
            uint32_t slot = m.wasm->getTableElementBase() + i;
            uint64_t taken = 0;
            if (slot >= size) {
                return __LINE__;
            }
            std::memcpy(&taken, t.entry(slot) + LinkSetTable::code, 8);
            if (taken != 0) {
                return __LINE__; /* two modules claim one slot */
            }
            table_put(t, slot, m, body, ids[k][sig]);
        }
    }
    for (const GotSlot& g : g_got) {
        Member& m = set[g.member];
        uint32_t type_index = 0;
        uint32_t body = m.wasm->findExportedFunctionBodyOffset(g.name.c_str(), g.name.size());
        if (g.slot >= size || body == UINT32_MAX ||
            !dylink_func_type_index(&m.module, g.index, &type_index)) {
            return __LINE__;
        }
        table_put(t, g.slot, m, body, ids[g.member][type_index]);
    }
    for (size_t k = 0; k < set.size(); ++k) {
        set[k].wasm->bindLinkSetTable(reinterpret_cast<uintptr_t>(t.entry(0)),
                                      vb::Span<uint32_t const>(ids[k].data(), ids[k].size()));
    }
    return 0;
}

bool has_export(const dylink_module_t& m, const char* name) {
    dylink_str_t want = {reinterpret_cast<const uint8_t*>(name),
                         static_cast<uint32_t>(std::strlen(name))};
    dylink_export_t exp;
    return dylink_find_export(&m, want, DYLINK_KIND_FUNC, &exp) != 0;
}

} // namespace

void init_environment() {
    vb::WasmModule::initEnvironment(std::malloc, hook_realloc, hook_free);
}

void set_host_imports(const HostImport* imports, size_t count) {
    g_host_imports = imports;
    g_host_import_count = count;
}

const std::vector<GotSlot>& got_slots() {
    return g_got;
}

SharedMemory::~SharedMemory() {
    g_link_set.clear();
    for (const Window& w : g_windows) {
        munmap(w.reserve, w.reserve_len);
    }
    g_windows.clear();
    if (fd >= 0) {
        close(fd);
    }
}

uint8_t* SharedTable::entry(uint32_t i) {
    return reinterpret_cast<uint8_t*>(words.data() + 1) +
           (static_cast<size_t>(i) << LinkSetTable::entrySizeLog2);
}

int32_t bind_imports(std::vector<Member>& set, std::vector<dylink_member_t>& members,
                     uint32_t index, const dylink_layout_out_t& layout, uint32_t memory_pages) {
    Member& m = set[index];
    m.names.reserve(128); /* c_str()s stay valid */
    dylink_iter_t it = {};
    dylink_import_t imp;
    while (dylink_import_next(&m.module, &it, &imp)) {
        dylink_binding_t b;
        int32_t rc = dylink_resolve(members.data(),
                                    static_cast<uint32_t>(members.size()),
                                    index,
                                    &imp,
                                    layout.memory_end,
                                    static_cast<uint32_t>(memory_pages * 65536u),
                                    host_known,
                                    &b);
        if (rc != 0) {
            return rc;
        }
        const char* module = keep(m, str(imp.module));
        const char* name = keep(m, str(imp.name));
        switch (b.kind) {
        case DYLINK_BIND_LINK_MEMORY:
            m.globals.push_back(vb::GlobalSymbol::fromUInt32(module, name, memory_pages));
            break;
        case DYLINK_BIND_LINK_TABLE:
            m.globals.push_back(vb::GlobalSymbol::fromUInt32(module, name, layout.table_size));
            break;
        case DYLINK_BIND_VALUE:
            if (imp.kind == DYLINK_KIND_FUNC) {
                return WASMOS_ERR_DL_UNRESOLVED; /* weak function: not in the fixtures */
            }
            if (b.got_func) {
                b.value = static_cast<int32_t>(
                    got_slot(b.member, b.index, str(imp.name), layout.got_func_base));
            }
            m.globals.push_back(vb::GlobalSymbol::fromInt32(module, name, b.value));
            break;
        case DYLINK_BIND_FUNC: {
            if (g_closures_used == kThunks) {
                return WASMOS_ERR_DL_LAYOUT;
            }
            int slot = g_closures_used++;
            g_closures[slot].target = set[b.member].wasm.get();
            g_closures[slot].name = str(imp.name);
            dylink_str_t type;
            if (!dylink_type_signature(&m.module, imp.type_index, &type)) {
                return WASMOS_ERR_DL_SIGNATURE;
            }
            vb::NativeSymbol sym;
            sym.linkage = vb::NativeSymbol::Linkage::DYNAMIC;
            sym.moduleName = module;
            sym.symbol = name;
            sym.signature = keep(m, warp_signature(type));
            sym.ptr = reinterpret_cast<void const*>(Thunks::fns[slot]);
            sym.importVersion = vb::NativeSymbol::ImportFnVersion::V2;
            m.functions.push_back(sym);
            break;
        }
        case DYLINK_BIND_HOST: {
            const HostImport* h =
                find_host_import(imp.module.bytes, imp.module.len, imp.name.bytes, imp.name.len);
            if (h == nullptr) {
                return WASMOS_ERR_DL_UNRESOLVED;
            }
            vb::NativeSymbol sym;
            sym.linkage = vb::NativeSymbol::Linkage::DYNAMIC;
            sym.moduleName = module;
            sym.symbol = name;
            sym.signature = h->signature;
            sym.ptr = reinterpret_cast<void const*>(h->fn);
            sym.importVersion = vb::NativeSymbol::ImportFnVersion::V2;
            m.functions.push_back(sym);
            break;
        }
        default:
            return WASMOS_ERR_DL_UNRESOLVED;
        }
    }
    return 0;
}

void memory_bind(std::vector<Member>& set, uint32_t max_pages) {
    uintptr_t cell = reinterpret_cast<uintptr_t>(set[0].wasm->getLinearMemoryRegion(0u, 0u)) -
                     static_cast<uintptr_t>(Basedata::FromEnd::linMemWasmSize);
    for (Member& m : set) {
        m.wasm->bindLinkSetMemory(cell, max_pages);
    }
}

uint8_t* basedata_field(const Member& m, int32_t from_end) {
    return m.wasm->getLinearMemoryRegion(0u, 0u) - from_end;
}

uint32_t* stack_pointer_cell(const Member& m) {
    if (m.stack_pointer_slot == UINT32_MAX) {
        return nullptr;
    }
    uint8_t* job = m.wasm->getLinearMemoryRegion(0u, 0u) - m.basedata;
    return reinterpret_cast<uint32_t*>(job + Basedata::FromStart::linkData + m.stack_pointer_slot);
}

int load(LinkSet& ls, const std::string& dir, const std::vector<File>& files, uint32_t pages,
         uint32_t stack_size) {
    const uint32_t count = static_cast<uint32_t>(files.size());
    std::vector<Member>& set = ls.members;
    std::vector<dylink_member_t>& members = ls.plan;
    g_closures_used = 0;
    g_got.clear();
    set.resize(count);
    members.assign(count, dylink_member_t{});
    for (uint32_t i = 0; i < count; ++i) {
        set[i].bytes = read_file(dir, files[i].name);
        if (set[i].bytes.empty() || dylink_module_parse(set[i].bytes.data(),
                                                        static_cast<uint32_t>(set[i].bytes.size()),
                                                        &set[i].module) != 0) {
            return __LINE__;
        }
        members[i].module = &set[i].module;
        members[i].soname = {reinterpret_cast<const uint8_t*>(files[i].soname),
                             static_cast<uint32_t>(std::strlen(files[i].soname))};
        members[i].stack_size =
            imports_global(set[i].module, "env", "__stack_pointer") ? stack_size : 0u;
    }
    /* The kernel loads a module with neither dylink.0 nor a library as a plain
     * module, not as a link set (wasm_driver_start, src/kernel/warp_driver.cpp). */
    if (count == 1u && set[0].module.has_dylink == 0) {
        return __LINE__;
    }
    if (dylink_check_roles(members.data(), count) != 0) {
        return __LINE__;
    }
    dylink_layout_in_t in = {
        1024u, pages * 65536u, 1u, dylink_count_got_func(members.data(), count)};
    const bool fixed = dylink_main_is_fixed(members.data()) != 0;
    if (fixed) {
        if (!fixed_main_layout(set[0].module, in, ls.heap_base)) {
            return __LINE__;
        }
        pages = set[0].module.memory_min_pages > pages ? set[0].module.memory_min_pages : pages;
    }
    ls.pages = pages;
    /* Room for the memory to grow (test_memory_grown_by_one_instance_is_seen_by_all). */
    if (!shared_memory_create(ls.shm, static_cast<size_t>(2u * pages * 65536u))) {
        return __LINE__;
    }
    if (dylink_plan_layout(members.data(), count, &in, &ls.layout) != 0) {
        return __LINE__;
    }
    if (!fixed) {
        ls.heap_base = ls.layout.memory_end;
    }
    std::vector<uint32_t> order(count);
    if (dylink_plan_init_order(members.data(), count, order.data()) != 0) {
        return __LINE__;
    }

    vb::ILogger logger;
    g_link_set.clear();
    g_windows.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        set[i].wasm.reset(new vb::WasmModule(logger));
        set[i].wasm->setLinkSetMember(true);
    }
    /* Compile and instantiate each module over its window; its start function
     * (data and bss) runs at instantiation, before any other module's code. */
    for (uint32_t i = 0; i < count; ++i) {
        if (bind_imports(set, members, i, ls.layout, pages) != 0) {
            return __LINE__;
        }
        Member& m = set[i];
        vb::WasmModule::CompileResult compiled = m.wasm->compile(
            vb::Span<uint8_t const>(m.bytes.data(), m.bytes.size()),
            vb::Span<vb::NativeSymbol const>(m.functions.data(), m.functions.size()),
            vb::Span<vb::GlobalSymbol const>(),
            false);
        vb::BinaryModule binary;
        binary.init(compiled.getModule().span());
        uint32_t basedata =
            Basedata::length(binary.getLinkDataLength(), binary.getStacktraceEntryCount());
        m.basedata = basedata;
        m.stack_pointer_slot = binding_slot(binary, "env", "__stack_pointer");
        if (m.stack_pointer_slot == UINT32_MAX) {
            m.stack_pointer_slot = exported_global_slot(binary, "__stack_pointer");
        }
        g_windows.emplace_back();
        if (!window_map(ls.shm, basedata, g_windows.back())) {
            return __LINE__;
        }
        g_pending = &g_windows.back();
        m.wasm->setSharedLinearMemory(link_set_pages, nullptr);
        m.wasm->setLinkSetValues(
            vb::Span<vb::GlobalSymbol const>(m.globals.data(), m.globals.size()));
        m.wasm->initFromCompiledBinary(
            compiled.getModule().span(),
            vb::Span<vb::NativeSymbol const>(m.functions.data(), m.functions.size()),
            compiled.getDebugSymbol().span());
        if (g_pending != nullptr ||
            m.wasm->getLinearMemoryRegion(0u, 0u) != g_windows.back().job + basedata) {
            return __LINE__;
        }
        g_link_set.push_back(m.wasm.get());
    }
    int rc = table_bind(ls.table, set, ls.layout.table_size);
    if (rc != 0) {
        return rc;
    }
    memory_bind(set, 65536u);
    /* Initialisation (doc 41, "Initialisation"): dependencies first. */
    for (uint32_t k = 0; k < count; ++k) {
        Member& m = set[order[k]];
        m.wasm->start(stack_fence());
        if (has_export(m.module, "__wasm_apply_data_relocs")) {
            m.wasm->callExportedFunctionWithName<0>(stack_fence(), "__wasm_apply_data_relocs");
        }
        if (has_export(m.module, "__wasm_call_ctors")) {
            m.wasm->callExportedFunctionWithName<0>(stack_fence(), "__wasm_call_ctors");
        }
    }
    return 0;
}

} // namespace warp_link_set
