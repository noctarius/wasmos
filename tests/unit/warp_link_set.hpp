/* warp_link_set.hpp - a dylink.0 link set loaded through the host-native WARP
 * JIT for the host unit suites (test_warp_dylink, test_warp_interleave), with
 * its imports bound by the link-set core (src/kernel/dylink.c) the way the
 * kernel loader binds them (docs/architecture/41-dynamic-libraries.md, "WARP:
 * One Instance per Module").
 *
 * Every module of a link set is its own vb::WasmModule. Their linear memories
 * are windows onto ONE shared memory object, each mapped right behind the
 * instance's own basedata, so a wasm address means the same byte in every
 * instance. A function import bound to another module's export is a WARP V2
 * import (params and results in 8-byte slots) whose thunk calls that export
 * through the target instance's export wrapper, which reads its arguments in
 * the same 8-byte slots. A function import no member defines binds to one of
 * the suite's host functions (set_host_imports).
 *
 * WARP is compiled for the build host's ISA, so the code that runs is the
 * kernel's compiler emitting for this machine. One link set is loaded at a
 * time: the windows, the thunks and the GOT.func slots are process state. */
#ifndef WASMOS_TESTS_WARP_LINK_SET_HPP
#define WASMOS_TESTS_WARP_LINK_SET_HPP

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "src/WasmModule/WasmModule.hpp"
#include "src/core/common/GlobalSymbol.hpp"
#include "src/core/common/NativeSymbol.hpp"

extern "C" {
#include "dylink.h"
}

namespace warp_link_set {

/* WARP's environment (WasmModule::initEnvironment) with the allocation hooks
 * that place each instance's job memory in front of its window. Called once,
 * before the first load; vb::WasmModule::destroyEnvironment ends it. */
void init_environment();

/* The lowest native stack address the JIT code may reach (WARP's stack fence,
 * WasmModule::setStackTop): 256 KiB below the caller's frame, on the calling
 * thread's own stack. */
uint8_t* stack_fence();

/* The bytes of `dir`/`name`; empty when it cannot be read. */
std::vector<uint8_t> read_file(const std::string& dir, const char* name);

/* A host function an import binds to when no member defines it (doc 41,
 * "Symbol Resolution"), as a WARP V2 import. */
struct HostImport {
    const char* module;
    const char* name;
    const char* signature; /* WARP's signature string, "(i)" */
    void (*fn)(uint8_t const* params, uint8_t* results, void* ctx);
};

/* The host functions the next loads bind; `imports` is borrowed and must
 * outlive every link set loaded with it. */
void set_host_imports(const HostImport* imports, size_t count);

/* One module of a link set. */
struct Member {
    std::vector<uint8_t> bytes;
    dylink_module_t module = {};
    std::unique_ptr<vb::WasmModule> wasm;
    std::vector<std::string> names; /* the symbols below borrow these */
    std::vector<vb::GlobalSymbol> globals;
    std::vector<vb::NativeSymbol> functions;
    uint32_t basedata = 0; /* job memory starts this far below linear memory */
    /* The link-data offset of the member's __stack_pointer: its
     * env.__stack_pointer import (LinkSetBinding::IMPORTED_GLOBAL) or, for a
     * fixed-layout main module, the mutable i32 global it defines and exports
     * as __stack_pointer (the exported-globals section); UINT32_MAX when it
     * has neither. */
    uint32_t stack_pointer_slot = UINT32_MAX;
};

/* A GOT.func entry's table slot: member `member`'s export `name`. */
struct GotSlot {
    uint32_t member = 0;
    uint32_t index = 0;
    std::string name;
    uint32_t slot = 0;
};

/* The GOT.func slots of the loaded link set, in assignment order. */
const std::vector<GotSlot>& got_slots();

/* The shared memory object every instance's window maps. Destroying it
 * unmaps every window; destroy the instances first. */
struct SharedMemory {
    int fd = -1;
    size_t size = 0;
    SharedMemory() = default;
    SharedMemory(const SharedMemory&) = delete;
    SharedMemory& operator=(const SharedMemory&) = delete;
    ~SharedMemory();
};

/* The table of the link set, laid out as LinkSetTable (basedataoffsets.hpp):
 * the u32 entry count 8 bytes before entry 0, then 32-byte entries {code,
 * linMem, jobMem, canonical signature id}. Canonical ids number the distinct
 * signatures of the link set from 1, so an id is the same in every module. */
struct SharedTable {
    std::vector<uint64_t> words;
    std::vector<std::string> signatures; /* id - 1 -> type encoding */
    uint8_t* entry(uint32_t i);
};

/* A module file of a link set, in load order: the main module first, then
 * the libraries breadth-first in NEEDED order. */
struct File {
    const char* name;
    const char* soname; /* "" for the main module */
};

/* A loaded link set. The members are destroyed before the memory they map. */
struct LinkSet {
    SharedMemory shm;
    std::vector<Member> members;
    SharedTable table;
    /* dylink_plan_layout's placement: memory_base, stack_low and stack_high
     * of each member, and the end of the last one (layout.memory_end). */
    std::vector<dylink_member_t> plan;
    dylink_layout_out_t layout = {};
    uint32_t pages = 0;
    /* Where the link set's heap starts, as the kernel's loader places it
     * (doc 41, "Memory Layout"): layout.memory_end for a position-independent
     * main module; a fixed-layout main module's exported __heap_base, or the
     * end of its initial memory when it exports none. */
    uint32_t heap_base = 0;
};

/* Loads `files` from `dir` as one link set over `pages` wasm pages, or a
 * fixed-layout main module's initial memory when that is larger (the shared
 * object has room for twice as many), with `stack_size` bytes of shadow
 * stack per module that imports __stack_pointer, binds every import,
 * instantiates every module over its window and initialises them dependencies
 * first (doc 41, "Initialisation"). Returns 0 or __LINE__; refuses a single
 * module without dylink.0, which the kernel loads as a plain module, not as a
 * link set. */
int load(LinkSet& ls, const std::string& dir, const std::vector<File>& files, uint32_t pages,
         uint32_t stack_size);

/* Binds every import of member `index`: globals by value, the memory and the
 * table by the link set's size, functions of another member through a thunk,
 * the rest to the host imports. Returns 0 or the first failing dylink_resolve
 * code. */
int32_t bind_imports(std::vector<Member>& set, std::vector<dylink_member_t>& members,
                     uint32_t index, const dylink_layout_out_t& layout, uint32_t memory_pages);

/* Binds every member's memory.size and memory.grow to main's own size, with
 * `max_pages` as the link set's maximum (Runtime::bindLinkSetMemory), as the
 * kernel's warp_link_memory_bind does with ring-3 addresses. */
void memory_bind(std::vector<Member>& set, uint32_t max_pages);

/* The cell member `m` keeps its __stack_pointer in (in its link data, read and
 * written by its code: a link-set member keeps no global in a register), or
 * nullptr when it neither imports one nor exports one it defines. */
uint32_t* stack_pointer_cell(const Member& m);

/* Instance `m`'s basedata field `from_end` bytes below its linear memory
 * (Basedata::FromEnd). */
uint8_t* basedata_field(const Member& m, int32_t from_end);

} // namespace warp_link_set

#endif
