/* Loads dylink.0 modules through the host-native WARP JIT, with their imports
 * bound by the link-set core (src/kernel/dylink.c), the way the kernel loader
 * binds them (docs/architecture/41-dynamic-libraries.md, "WARP: One Instance
 * per Module").
 *
 * Every module of a link set is its own vb::WasmModule. Their linear memories
 * are windows onto ONE shared memory object, each mapped right behind the
 * instance's own basedata, so a wasm address means the same byte in every
 * instance. A function import bound to another module's export is a WARP V2
 * import (params and results in 8-byte slots) whose thunk calls that export
 * through the target instance's export wrapper, which reads its arguments in
 * the same 8-byte slots.
 *
 * WARP is compiled for the build host's ISA (as for test_warp_wasm_coroutine),
 * so the code that runs is the kernel's compiler emitting for this machine.
 * argv[1] is the fixture directory (tests/unit/fixtures/dylink). Each case
 * returns 0 to pass or __LINE__ to fail (test_shuffle.h). */
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "src/WasmModule/WasmModule.hpp"
#include "src/core/common/BinaryModule.hpp"
#include "src/core/common/GlobalSymbol.hpp"
#include "src/core/common/ILogger.hpp"
#include "src/core/common/NativeSymbol.hpp"
#include "src/core/common/Span.hpp"
#include "src/core/common/basedataoffsets.hpp"
#include "src/core/runtime/TrapException.hpp"

extern "C" {
#include "dylink.h"
#include "wasmos_status.h"
}

#include "test_shuffle.h"

namespace {

std::string g_dir;

std::vector<uint8_t> read_fixture(const char* name) {
    std::ifstream input(g_dir + "/" + name, std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(input)),
                                std::istreambuf_iterator<char>());
}

/* The lowest native stack address the JIT code may reach (WARP's stack fence,
 * WasmModule::setStackTop): 256 KiB below this frame, on the thread's own
 * stack. */
uint8_t* stack_fence() {
    uint8_t marker = 0;
    return reinterpret_cast<uint8_t*>(reinterpret_cast<uintptr_t>(&marker) -
                                      static_cast<uintptr_t>(256u * 1024u));
}

std::string str(dylink_str_t s) {
    return std::string(reinterpret_cast<const char*>(s.bytes), s.len);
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

struct SharedMemory {
    int fd = -1;
    size_t size = 0;
    ~SharedMemory() {
        g_link_set.clear();
        for (const Window& w : g_windows) {
            munmap(w.reserve, w.reserve_len);
        }
        g_windows.clear();
        if (fd >= 0) {
            close(fd);
        }
    }
};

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

/* --- A link set ----------------------------------------------------------- */

struct Member {
    std::vector<uint8_t> bytes;
    dylink_module_t module = {};
    std::unique_ptr<vb::WasmModule> wasm;
    std::vector<std::string> names; /* the symbols below borrow these */
    std::vector<vb::GlobalSymbol> globals;
    std::vector<vb::NativeSymbol> functions;
    uint32_t basedata = 0; /* job memory starts this far below linear memory */
};

/* A GOT.func entry's table slot: member `member`'s export `name`. */
struct GotSlot {
    uint32_t member = 0;
    uint32_t index = 0;
    std::string name;
    uint32_t slot = 0;
};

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

/* The test's one host function, env.sink (a no-op), for a library loaded
 * without main: the fall-through to host calls (doc 41, "Symbol Resolution"). */
int host_known(const uint8_t* module, uint32_t module_len, const uint8_t* name, uint32_t name_len) {
    return module_len == 3 && std::memcmp(module, "env", 3) == 0 && name_len == 4 &&
           std::memcmp(name, "sink", 4) == 0;
}

void host_sink(uint8_t const* params, uint8_t* results, void* ctx) {
    static_cast<void>(params);
    static_cast<void>(results);
    static_cast<void>(ctx);
}

/* Binds every import of member `index`: globals by value, the memory and the
 * table by the link set's size, functions of another member through a thunk.
 * Returns 0 or the first failing dylink_resolve code. */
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
            vb::NativeSymbol sym;
            sym.linkage = vb::NativeSymbol::Linkage::DYNAMIC;
            sym.moduleName = module;
            sym.symbol = name;
            sym.signature = "(i)";
            sym.ptr = reinterpret_cast<void const*>(&host_sink);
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

/* --- The shared funcref table ---------------------------------------------
 * The table of the link set, laid out as LinkSetTable (basedataoffsets.hpp):
 * the u32 entry count 8 bytes before entry 0, then 32-byte entries {code,
 * linMem, jobMem, canonical signature id}. Canonical ids number the distinct
 * signatures of the link set from 1, so an id is the same in every module. */

struct SharedTable {
    std::vector<uint64_t> words;
    std::vector<std::string> signatures; /* id - 1 -> type encoding */
    uint8_t* entry(uint32_t i) {
        return reinterpret_cast<uint8_t*>(words.data() + 1) +
               (static_cast<size_t>(i) << LinkSetTable::entrySizeLog2);
    }
};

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

/* Binds every member's memory.size and memory.grow to main's own size, with
 * `max_pages` as the link set's maximum (Runtime::bindLinkSetMemory), as the
 * kernel's warp_link_memory_bind does with ring-3 addresses. */
void memory_bind(std::vector<Member>& set, uint32_t max_pages) {
    uintptr_t cell = reinterpret_cast<uintptr_t>(set[0].wasm->getLinearMemoryRegion(0u, 0u)) -
                     static_cast<uintptr_t>(Basedata::FromEnd::linMemWasmSize);
    for (Member& m : set) {
        m.wasm->bindLinkSetMemory(cell, max_pages);
    }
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

/* The fixture link set (main.wasm NEEDS liba.wlp NEEDS libb.wlp), loaded and
 * initialised in dependency order. Returns 0 or __LINE__. */
int load_fixture_set(SharedMemory& shm, std::vector<Member>& set, SharedTable& table) {
    const char* files[] = {"main.wasm", "liba.wlp", "libb.wlp"};
    const char* sonames[] = {"", "liba.wlp", "libb.wlp"};
    constexpr uint32_t kPages = 16u;
    g_closures_used = 0;
    g_got.clear();
    /* Room for the memory to grow (test_memory_grown_by_one_instance_is_seen_by_all). */
    if (!shared_memory_create(shm, static_cast<size_t>(2u * kPages * 65536u))) {
        return __LINE__;
    }
    set.resize(3);
    std::vector<dylink_member_t> members(3);
    for (uint32_t i = 0; i < 3u; ++i) {
        set[i].bytes = read_fixture(files[i]);
        if (set[i].bytes.empty() || dylink_module_parse(set[i].bytes.data(),
                                                        static_cast<uint32_t>(set[i].bytes.size()),
                                                        &set[i].module) != 0) {
            return __LINE__;
        }
        members[i].module = &set[i].module;
        members[i].soname = {reinterpret_cast<const uint8_t*>(sonames[i]),
                             static_cast<uint32_t>(std::strlen(sonames[i]))};
        members[i].stack_size =
            imports_global(set[i].module, "env", "__stack_pointer") ? 16u * 1024u : 0u;
    }
    if (dylink_check_roles(members.data(), 3u) != 0) {
        return __LINE__;
    }
    dylink_layout_in_t in = {1024u, kPages * 65536u, 1u, dylink_count_got_func(members.data(), 3u)};
    dylink_layout_out_t layout;
    if (dylink_plan_layout(members.data(), 3u, &in, &layout) != 0) {
        return __LINE__;
    }
    uint32_t order[3];
    if (dylink_plan_init_order(members.data(), 3u, order) != 0) {
        return __LINE__;
    }

    vb::ILogger logger;
    g_link_set.clear();
    g_windows.reserve(3);
    for (uint32_t i = 0; i < 3u; ++i) {
        set[i].wasm.reset(new vb::WasmModule(logger));
        set[i].wasm->setLinkSetMember(true);
    }
    /* Compile and instantiate each module over its window; its start function
     * (data and bss) runs at instantiation, before any other module's code. */
    for (uint32_t i = 0; i < 3u; ++i) {
        if (bind_imports(set, members, i, layout, kPages) != 0) {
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
        g_windows.emplace_back();
        if (!window_map(shm, basedata, g_windows.back())) {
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
    int rc = table_bind(table, set, layout.table_size);
    if (rc != 0) {
        return rc;
    }
    memory_bind(set, 65536u);
    /* Initialisation (doc 41, "Initialisation"): dependencies first. */
    for (uint32_t k = 0; k < 3u; ++k) {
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

/* --- Cases ---------------------------------------------------------------- */

/* Compiles libb.wlp as a link-set member the way warp_aot does: its own
 * imports bound by name only, no link-set value given, so the binary holds no
 * load address (doc 41, "WARP: One Instance per Module"). */
vb::WasmModule::CompileResult compile_libb_unbound(const std::vector<uint8_t>& bytes) {
    static const vb::NativeSymbol sink = [] {
        vb::NativeSymbol sym;
        sym.linkage = vb::NativeSymbol::Linkage::DYNAMIC;
        sym.moduleName = "env";
        sym.symbol = "sink";
        sym.signature = "(i)";
        sym.ptr = reinterpret_cast<void const*>(&host_sink);
        sym.importVersion = vb::NativeSymbol::ImportFnVersion::V2;
        return sym;
    }();
    vb::ILogger logger;
    vb::WasmModule compiler(logger);
    compiler.setLinkSetMember(true);
    return compiler.compile(vb::Span<uint8_t const>(bytes.data(), bytes.size()),
                            vb::Span<vb::NativeSymbol const>(&sink, 1u),
                            vb::Span<vb::GlobalSymbol const>(),
                            false);
}

/* libb.wlp on its own at `memory_base` (an imported memory, immutable imported
 * globals for its data-segment offset, and a mutable GOT.mem import bound by
 * value; doc 41, "The Link-Set Profile"), instantiated from `binary` with its
 * link-set values bound at instantiation. Its data lands at __memory_base,
 * its constructor runs through __wasm_call_ctors, and b_get reads the data
 * through the GOT entry: 40 (b_value) + 1 (constructor) + 1 (bss) = 42.
 * Returns 0 or __LINE__. */
int run_libb_at(const vb::WasmModule::CompileResult& binary, uint32_t memory_base) {
    std::vector<Member> set(1);
    Member& m = set[0];
    m.bytes = read_fixture("libb.wlp");
    if (m.bytes.empty() ||
        dylink_module_parse(m.bytes.data(), static_cast<uint32_t>(m.bytes.size()), &m.module) !=
            0) {
        return __LINE__;
    }
    std::vector<dylink_member_t> members(1);
    members[0].module = &m.module;
    members[0].memory_base = memory_base;
    members[0].table_base = 1u;
    dylink_layout_out_t layout = {memory_base + 1024u, 2u, 2u}; /* slot 1: b_div */
    vb::ILogger logger;
    m.wasm.reset(new vb::WasmModule(logger));
    m.wasm->setLinkSetMember(true);
    if (bind_imports(set, members, 0u, layout, 1u) != 0) {
        return __LINE__;
    }
    int32_t b_value_addr = -1;
    for (const vb::GlobalSymbol& g : m.globals) {
        if (std::strcmp(g.getFieldName(), "b_value") == 0) {
            b_value_addr = static_cast<int32_t>(g.getUInt32());
        }
    }
    if (b_value_addr < static_cast<int32_t>(memory_base)) {
        return __LINE__;
    }
    m.wasm->setLinkSetValues(vb::Span<vb::GlobalSymbol const>(m.globals.data(), m.globals.size()));
    m.wasm->initFromCompiledBinary(
        binary.getModule().span(),
        vb::Span<vb::NativeSymbol const>(m.functions.data(), m.functions.size()),
        binary.getDebugSymbol().span());
    m.wasm->start(stack_fence());
    m.wasm->callExportedFunctionWithName<0>(stack_fence(), "__wasm_call_ctors");
    auto result = m.wasm->callExportedFunctionWithName<1>(stack_fence(), "b_get", 1);
    if (result[0].i32 != 42) {
        std::fprintf(stderr, "b_get(1) at %u = %d\n", memory_base, result[0].i32);
        return __LINE__;
    }
    int32_t stored = 0;
    std::memcpy(
        &stored, m.wasm->getLinearMemoryRegion(static_cast<uint32_t>(b_value_addr), 4u), 4u);
    if (stored != 40) {
        return __LINE__;
    }
    /* b_div's element is at slot __table_base + 0. */
    uint32_t body = 0;
    uint32_t sig = 0;
    if (m.wasm->getTableElementBase() != 1u || !m.wasm->getTableElement(0u, body, sig)) {
        return __LINE__;
    }
    return 0;
}

int test_a_library_runs_at_its_memory_base(void) {
    return run_libb_at(compile_libb_unbound(read_fixture("libb.wlp")), 1024u);
}

/* One compiled binary of a library serves every load address (doc 41, "WARP:
 * One Instance per Module"; the AOT build of a library): compiled once without
 * any link-set value, then instantiated at two memory bases, its data, its
 * GOT entry and its code follow each base. */
int test_one_compiled_library_serves_two_load_addresses(void) {
    vb::WasmModule::CompileResult binary = compile_libb_unbound(read_fixture("libb.wlp"));
    int rc = run_libb_at(binary, 1024u);
    return rc != 0 ? rc : run_libb_at(binary, 8192u);
}

/* Three instances over one memory: liba calls into main (a_call_main:
 * main_callback(1) = 2) and reads libb's data through its GOT.mem entry
 * (b_value = 40), 42 in all; main reads liba's relocated data through its own
 * GOT entry; and a byte written through one window reads back through every
 * other. */
int test_a_link_set_shares_memory_and_calls_across_modules(void) {
    SharedMemory shm;
    std::vector<Member> set;
    SharedTable table;
    int rc = load_fixture_set(shm, set, table);
    if (rc != 0) {
        return rc;
    }
    auto r = set[1].wasm->callExportedFunctionWithName<1>(stack_fence(), "a_call_main", 1);
    if (r[0].i32 != 42) {
        std::fprintf(stderr, "a_call_main(1) = %d\n", r[0].i32);
        return __LINE__;
    }
    /* a_stack keeps an array on liba's own shadow stack and hands main a
     * pointer into it: v[3] = 5 + 3. */
    r = set[1].wasm->callExportedFunctionWithName<1>(stack_fence(), "a_stack", 5);
    if (r[0].i32 != 8) {
        std::fprintf(stderr, "a_stack(5) = %d\n", r[0].i32);
        return __LINE__;
    }
    /* The weak a_optional is defined nowhere: its GOT.func entry is 0. */
    r = set[1].wasm->callExportedFunctionWithName<1>(stack_fence(), "a_has_optional");
    if (r[0].i32 != 0) {
        return __LINE__;
    }
    uint8_t* a = set[0].wasm->getLinearMemoryRegion(60000u, 1u);
    uint8_t* b = set[2].wasm->getLinearMemoryRegion(60000u, 1u);
    if (a == b) {
        return __LINE__; /* windows are distinct mappings */
    }
    *a = 0x5A;
    return *b == 0x5A ? 0 : __LINE__;
}

/* libb executes memory.grow (as the allocator's module does, doc 41 rule 5);
 * main, whose own memory.size never changed, reads and writes the grown pages,
 * and the bytes are the same through libb's window. */
int test_memory_grown_by_one_instance_is_seen_by_all(void) {
    SharedMemory shm;
    std::vector<Member> set;
    SharedTable table;
    int rc = load_fixture_set(shm, set, table);
    if (rc != 0) {
        return rc;
    }
    auto r = set[2].wasm->callExportedFunctionWithName<1>(stack_fence(), "b_grow", 1);
    if (r[0].i32 != 16) {
        std::fprintf(stderr, "b_grow(1) = %d\n", r[0].i32);
        return __LINE__;
    }
    uint32_t const offset = 16u * 65536u + 100u;
    uint8_t* from_main = set[0].wasm->getLinearMemoryRegion(offset, 4u);
    uint8_t* from_b = set[2].wasm->getLinearMemoryRegion(offset, 4u);
    *from_main = 0xA5;
    if (*from_b != 0xA5) {
        return __LINE__;
    }
    /* Past the grown size stays out of bounds for every instance. */
    try {
        static_cast<void>(set[0].wasm->getLinearMemoryRegion(17u * 65536u, 1u));
    } catch (const std::exception&) {
        return 0;
    }
    return __LINE__;
}

/* memory.size and memory.grow of every instance go through one size, main's:
 * after libb grows by a page, liba's memory.size and main's size say so, and
 * the next grow starts from the grown size. Past the link set's maximum
 * memory.grow fails with -1 and leaves the size. */
int test_memory_size_is_one_cell_for_the_link_set(void) {
    SharedMemory shm;
    std::vector<Member> set;
    SharedTable table;
    int rc = load_fixture_set(shm, set, table);
    if (rc != 0) {
        return rc;
    }
    memory_bind(set, 18u);
    auto r = set[2].wasm->callExportedFunctionWithName<1>(stack_fence(), "b_grow", 1);
    if (r[0].i32 != 16) {
        std::fprintf(stderr, "b_grow(1) = %d\n", r[0].i32);
        return __LINE__;
    }
    r = set[1].wasm->callExportedFunctionWithName<1>(stack_fence(), "a_mem_size");
    if (r[0].i32 != 17 || set[0].wasm->getLinearMemorySizeInPages() != 17u) {
        std::fprintf(stderr,
                     "a_mem_size() = %d, main %u\n",
                     r[0].i32,
                     set[0].wasm->getLinearMemorySizeInPages());
        return __LINE__;
    }
    r = set[2].wasm->callExportedFunctionWithName<1>(stack_fence(), "b_grow", 1);
    if (r[0].i32 != 17) {
        return __LINE__;
    }
    r = set[2].wasm->callExportedFunctionWithName<1>(stack_fence(), "b_grow", 1);
    if (r[0].i32 != -1) {
        std::fprintf(stderr, "b_grow past the maximum = %d\n", r[0].i32);
        return __LINE__;
    }
    r = set[1].wasm->callExportedFunctionWithName<1>(stack_fence(), "a_mem_size");
    return r[0].i32 == 18 ? 0 : __LINE__;
}

/* liba calls main's static `twice` through a function pointer (a_apply):
 * call_indirect from liba's instance through the shared table into main's
 * instance and back, then b_get in libb: twice(4) + b_get(4) = 8 + (40 + 1 +
 * 4) = 53. main's own wasmos_main does the same from main's side (a_apply in
 * liba with main's pointer) plus a_call_main: 2 * 7 + (40 + 1 + 7) + 42. */
int test_call_indirect_switches_to_the_target_instance(void) {
    SharedMemory shm;
    std::vector<Member> set;
    SharedTable table;
    int rc = load_fixture_set(shm, set, table);
    if (rc != 0) {
        return rc;
    }
    auto r = set[0].wasm->callExportedFunctionWithName<1>(stack_fence(), "wasmos_main");
    if (r[0].i32 != 14 + 48 + 42) {
        std::fprintf(stderr, "wasmos_main() = %d\n", r[0].i32);
        return __LINE__;
    }
    /* libb's own pointer: liba calls b_div in libb's instance. */
    auto f = set[2].wasm->callExportedFunctionWithName<1>(stack_fence(), "b_get_div");
    r = set[1].wasm->callExportedFunctionWithName<1>(stack_fence(), "a_apply", f[0].i32, 4);
    if (r[0].i32 != 25 + (40 + 1 + 4)) {
        std::fprintf(stderr, "a_apply(b_div, 4) = %d\n", r[0].i32);
        return __LINE__;
    }
    /* Every instance is usable afterwards: the switch restored each one. */
    r = set[2].wasm->callExportedFunctionWithName<1>(stack_fence(), "b_get", 0);
    return r[0].i32 == 40 + 1 + 0 ? 0 : __LINE__;
}

/* liba's GOT.func.main_callback is a table slot after the elements, filled
 * with main's export: a_apply(a_get_fn(), 3) = main_callback(3) + b_get(3) =
 * 6 + (40 + 1 + 3). */
int test_got_func_entry_calls_the_defining_instance(void) {
    SharedMemory shm;
    std::vector<Member> set;
    SharedTable table;
    int rc = load_fixture_set(shm, set, table);
    if (rc != 0) {
        return rc;
    }
    auto f = set[1].wasm->callExportedFunctionWithName<1>(stack_fence(), "a_get_fn");
    if (g_got.empty() || static_cast<uint32_t>(f[0].i32) != g_got[0].slot) {
        return __LINE__;
    }
    auto r = set[1].wasm->callExportedFunctionWithName<1>(stack_fence(), "a_apply", f[0].i32, 3);
    if (r[0].i32 != 6 + 44) {
        std::fprintf(stderr, "a_apply(main_callback, 3) = %d\n", r[0].i32);
        return __LINE__;
    }
    /* An empty slot and a slot past the table trap in the caller. */
    try {
        static_cast<void>(
            set[1].wasm->callExportedFunctionWithName<1>(stack_fence(), "a_apply", 0, 1));
        return __LINE__;
    } catch (const vb::TrapException& trap) {
        if (trap.getTrapCode() != vb::TrapCode::CALLED_FUNCTION_NOT_LINKED) {
            return __LINE__;
        }
    }
    /* A trap in the caller's own instance leaves it usable. */
    try {
        static_cast<void>(
            set[1].wasm->callExportedFunctionWithName<1>(stack_fence(), "a_apply", 1000, 1));
        return __LINE__;
    } catch (const vb::TrapException& trap) {
        if (trap.getTrapCode() != vb::TrapCode::INDIRECTCALL_OUTOFBOUNDS) {
            return __LINE__;
        }
    }
    return 0;
}

/* b_div(0) traps (`unreachable`) inside libb's instance, entered
 * from liba by call_indirect: the trap unwinds to the native entry of the
 * chain and is reported as WARP's trap (doc 41, rule 6: the process ends). */
int test_trap_in_the_target_instance_unwinds_the_chain(void) {
    SharedMemory shm;
    std::vector<Member> set;
    SharedTable table;
    int rc = load_fixture_set(shm, set, table);
    if (rc != 0) {
        return rc;
    }
    auto f = set[2].wasm->callExportedFunctionWithName<1>(stack_fence(), "b_get_div");
    try {
        static_cast<void>(
            set[1].wasm->callExportedFunctionWithName<1>(stack_fence(), "a_apply", f[0].i32, 0));
    } catch (const vb::TrapException& trap) {
        return trap.getTrapCode() == vb::TrapCode::UNREACHABLE ? 0 : __LINE__;
    }
    return __LINE__;
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::fprintf(stderr, "usage: %s fixture-dir\n", argv[0]);
        return 2;
    }
    g_dir = argv[1];
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_a_library_runs_at_its_memory_base),
        WASMOS_TEST_CASE(test_one_compiled_library_serves_two_load_addresses),
        WASMOS_TEST_CASE(test_a_link_set_shares_memory_and_calls_across_modules),
        WASMOS_TEST_CASE(test_memory_grown_by_one_instance_is_seen_by_all),
        WASMOS_TEST_CASE(test_memory_size_is_one_cell_for_the_link_set),
        WASMOS_TEST_CASE(test_call_indirect_switches_to_the_target_instance),
        WASMOS_TEST_CASE(test_got_func_entry_calls_the_defining_instance),
        WASMOS_TEST_CASE(test_trap_in_the_target_instance_unwinds_the_chain),
    };
    vb::WasmModule::initEnvironment(std::malloc, hook_realloc, hook_free);
    int rc = 1;
    try {
        rc = wasmos_test_run_all(cases, static_cast<int>(sizeof(cases) / sizeof(cases[0])));
    } catch (const std::exception& error) {
        std::fprintf(stderr, "test_warp_dylink: WARP threw: %s\n", error.what());
        rc = 1;
    }
    vb::WasmModule::destroyEnvironment();
    return rc;
}
