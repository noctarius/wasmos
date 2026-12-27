/* Loads dylink.0 modules through the host-native WARP JIT, with their imports
 * bound by the link-set core (src/kernel/dylink.c), the way the kernel loader
 * binds them (docs/architecture/41-dynamic-libraries.md, "WARP: One Instance
 * per Module"); the loader is warp_link_set.hpp's.
 *
 * argv[1] is the fixture directory (tests/unit/fixtures/dylink). Each case
 * returns 0 to pass or __LINE__ to fail (test_shuffle.h). */
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <string>
#include <vector>

#include "src/WasmModule/WasmModule.hpp"
#include "src/core/common/GlobalSymbol.hpp"
#include "src/core/common/ILogger.hpp"
#include "src/core/common/NativeSymbol.hpp"
#include "src/core/common/Span.hpp"
#include "src/core/runtime/TrapException.hpp"

#include "warp_link_set.hpp"

extern "C" {
#include "dylink.h"
}

#include "test_shuffle.h"

namespace {

using warp_link_set::LinkSet;
using warp_link_set::Member;
using warp_link_set::stack_fence;

std::string g_dir;

std::vector<uint8_t> read_fixture(const char* name) {
    return warp_link_set::read_file(g_dir, name);
}

/* The test's one host function, env.sink (a no-op), for a library loaded
 * without main: the fall-through to host calls (doc 41, "Symbol Resolution"). */
void host_sink(uint8_t const* params, uint8_t* results, void* ctx) {
    static_cast<void>(params);
    static_cast<void>(results);
    static_cast<void>(ctx);
}

const warp_link_set::HostImport k_host_imports[] = {{"env", "sink", "(i)", &host_sink}};

/* The fixture link set (main.wasm NEEDS liba.wlp NEEDS libb.wlp), loaded and
 * initialised in dependency order. Returns 0 or __LINE__. */
int load_fixture_set(LinkSet& ls) {
    return warp_link_set::load(
        ls,
        g_dir,
        {{"main.wasm", ""}, {"liba.wlp", "liba.wlp"}, {"libb.wlp", "libb.wlp"}},
        16u,
        16u * 1024u);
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
    if (warp_link_set::bind_imports(set, members, 0u, layout, 1u) != 0) {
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
    LinkSet ls;
    int rc = load_fixture_set(ls);
    if (rc != 0) {
        return rc;
    }
    std::vector<Member>& set = ls.members;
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
    LinkSet ls;
    int rc = load_fixture_set(ls);
    if (rc != 0) {
        return rc;
    }
    std::vector<Member>& set = ls.members;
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
    LinkSet ls;
    int rc = load_fixture_set(ls);
    if (rc != 0) {
        return rc;
    }
    std::vector<Member>& set = ls.members;
    warp_link_set::memory_bind(set, 18u);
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
    LinkSet ls;
    int rc = load_fixture_set(ls);
    if (rc != 0) {
        return rc;
    }
    std::vector<Member>& set = ls.members;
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
    LinkSet ls;
    int rc = load_fixture_set(ls);
    if (rc != 0) {
        return rc;
    }
    std::vector<Member>& set = ls.members;
    auto f = set[1].wasm->callExportedFunctionWithName<1>(stack_fence(), "a_get_fn");
    const std::vector<warp_link_set::GotSlot>& got = warp_link_set::got_slots();
    if (got.empty() || static_cast<uint32_t>(f[0].i32) != got[0].slot) {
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
    LinkSet ls;
    int rc = load_fixture_set(ls);
    if (rc != 0) {
        return rc;
    }
    std::vector<Member>& set = ls.members;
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
    warp_link_set::init_environment();
    warp_link_set::set_host_imports(k_host_imports,
                                    sizeof(k_host_imports) / sizeof(k_host_imports[0]));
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
