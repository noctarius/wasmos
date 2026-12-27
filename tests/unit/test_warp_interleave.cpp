/* What green-thread coroutines of a WARP link set (docs/architecture/32, §52)
 * rely on in the shadow stacks of the instances, through host WARP and the
 * link-set loader of warp_link_set.hpp (docs/architecture/41-dynamic-
 * libraries.md).
 *
 * An activation is one call into an export of the link set, the unit a
 * coroutine suspends and resumes, on a native stack of its own
 * (warp_activations.hpp); env.suspend hands control back to the test, so
 * exactly one activation runs at a time.
 *
 * Every module of a link set has its own __stack_pointer (doc 41 rule 3), a
 * mutable global in its link data. Frames of an activation suspended in a
 * library lie on several of them at once. The interleaving cases switch every
 * member's __stack_pointer to a region of the activation's own and both
 * stack fences of every instance to the activation's native stack at each
 * suspension themselves, which pins the state a coroutine switch has to carry;
 * the trap targets are not part of it (no interleaving case traps).
 *
 * WARP bounds each member's __stack_pointer from below by the instance's
 * Basedata::FromEnd::shadowStackLow, the low end of the running activation's
 * region that the coroutine switcher installs (src/kernel/warp/activation.h):
 * the stack-pointer bound cases pin that check on its own, for the imported
 * __stack_pointer of a position-independent main module and of a library, and
 * for the one a fixed-layout main module defines and exports.
 *
 * The fixtures (tests/unit/fixtures/interleave) record where each
 * activation's frames lay in each module and count the words of its frames
 * that changed while it was suspended. argv[1] is the fixture directory. Each
 * case returns 0 to pass or __LINE__ to fail (test_shuffle.h). */
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <functional>
#include <string>
#include <vector>

#include "src/WasmModule/WasmModule.hpp"
#include "src/core/common/basedataoffsets.hpp"
#include "src/core/common/TrapCode.hpp"
#include "src/core/runtime/TrapException.hpp"

#include "warp_activations.hpp"
#include "warp_link_set.hpp"

#include "test_shuffle.h"

namespace {

using warp_link_set::File;
using warp_link_set::LinkSet;
using warp_link_set::Member;
using warp_link_set::stack_fence;

std::string g_dir;

/* Shadow stack a module gets from the layout, and the region an activation
 * gets per module. Every fixture frame is under 100 bytes. */
constexpr uint32_t kModuleStack = 16u * 1024u;
constexpr uint32_t kRegion = 4096u;
constexpr uint32_t kPages = 16u;

/* --- The link sets --------------------------------------------------------- */

/* A module's frame record (interleave.h, INTERLEAVE_LEVEL): the exports
 * <prefix>_frame_lo/_hi of member `member`. */
struct Frames {
    const char* prefix;
    uint32_t member;
};

struct SetSpec {
    const char* label;
    std::vector<File> files;
    std::vector<Frames> frames;
};

const SetSpec k_solo = {"solo", {{"solo.wasm", ""}}, {{"s", 0u}}};
/* A fixed-layout main module, which defines and exports its __stack_pointer,
 * with the library it calls: the kernel loads it as a link-set member only
 * with dylink.0 or a library (activation.h). */
const SetSpec k_fixed = {"fixed -> libb -> main",
                         {{"fixed.wasm", ""}, {"libb.wlp", "libb.wlp"}},
                         {{"m", 0u}, {"b", 1u}, {"cb", 0u}}};
const SetSpec k_pair = {"main2 -> libb -> main",
                        {{"main2.wasm", ""}, {"libb.wlp", "libb.wlp"}},
                        {{"m", 0u}, {"b", 1u}, {"cb", 0u}}};
const SetSpec k_chain = {"main3 -> liba -> libb -> main",
                         {{"main3.wasm", ""}, {"liba.wlp", "liba.wlp"}, {"libb.wlp", "libb.wlp"}},
                         {{"m", 0u}, {"a", 1u}, {"b", 2u}, {"cb", 0u}}};

LinkSet* g_ls = nullptr;

/* What env.suspend does in the running case. */
std::function<void(int32_t)> g_suspend;

void host_suspend(uint8_t const* params, uint8_t* results, void* ctx) {
    static_cast<void>(results);
    static_cast<void>(ctx);
    int32_t id = 0;
    std::memcpy(&id, params, sizeof id);
    g_suspend(id);
}

const warp_link_set::HostImport k_host_imports[] = {{"env", "suspend", "(i)", &host_suspend}};

int load_set(LinkSet& ls, const SetSpec& spec) {
    int rc = warp_link_set::load(ls, g_dir, spec.files, kPages, kModuleStack);
    if (rc != 0) {
        std::fprintf(stderr, "  loading %s failed at line %d\n", spec.label, rc);
        return rc;
    }
    g_ls = &ls;
    return 0;
}

uint32_t call_u32(Member& m, const char* name, int32_t arg) {
    return static_cast<uint32_t>(
        m.wasm->callExportedFunctionWithName<1>(stack_fence(), name, arg)[0].i32);
}

/* Every member's __stack_pointer, in member order (0 for none). */
std::vector<uint32_t> stack_pointers(const LinkSet& ls) {
    std::vector<uint32_t> out;
    for (const Member& m : ls.members) {
        uint32_t* cell = warp_link_set::stack_pointer_cell(m);
        out.push_back(cell ? *cell : 0u);
    }
    return out;
}

void set_stack_pointers(const LinkSet& ls, const std::vector<uint32_t>& values) {
    for (size_t i = 0; i < ls.members.size(); ++i) {
        uint32_t* cell = warp_link_set::stack_pointer_cell(ls.members[i]);
        if (cell) {
            *cell = values[i];
        }
    }
}

/* Points both native stack fences of every instance at an activation's native
 * stack: stackFence as WasmModule::setStackTop sets it for the instance an
 * export is entered on (Runtime::setStackFence keeps it 64 bytes above the
 * given fence), and nativeStackFence as the outermost export wrapper sets it
 * (stackFence + STACKSIZE_LEFT_BEFORE_NATIVE_CALL, libs/warp/src/config.hpp),
 * which every import call checks. An export entered while another activation
 * is suspended keeps the suspended one's nativeStackFence: on a native stack
 * below it, its first import call traps. */
void point_stack_fences(const LinkSet& ls, uint8_t* fence) {
    uint8_t* stack_fence = fence + 64;
    uint8_t* native_fence = stack_fence + STACKSIZE_LEFT_BEFORE_NATIVE_CALL;
    for (const Member& m : ls.members) {
        std::memcpy(warp_link_set::basedata_field(m, Basedata::FromEnd::stackFence),
                    &stack_fence,
                    sizeof stack_fence);
        std::memcpy(warp_link_set::basedata_field(m, Basedata::FromEnd::nativeStackFence),
                    &native_fence,
                    sizeof native_fence);
    }
}

/* Whether activation `id`'s frames in every module of `spec` lie in
 * [lo(member), hi(member)); prints the first that does not. */
bool frames_within(const SetSpec& spec, int32_t id, const std::function<uint32_t(uint32_t)>& lo,
                   const std::function<uint32_t(uint32_t)>& hi) {
    for (const Frames& f : spec.frames) {
        Member& m = g_ls->members[f.member];
        uint32_t flo = call_u32(m, (std::string(f.prefix) + "_frame_lo").c_str(), id);
        uint32_t fhi = call_u32(m, (std::string(f.prefix) + "_frame_hi").c_str(), id);
        if (flo < lo(f.member) || fhi > hi(f.member) || flo >= fhi) {
            std::fprintf(stderr,
                         "  %s: activation %d's %s frames [%#x, %#x) outside [%#x, %#x)\n",
                         spec.label,
                         id,
                         f.prefix,
                         flo,
                         fhi,
                         lo(f.member),
                         hi(f.member));
            return false;
        }
    }
    return true;
}

/* --- Interleaving ----------------------------------------------------------- */

using warp_activations::Activation;

/* The suite's state of an activation. */
struct Switched {
    std::vector<uint32_t> regions; /* per member: the top of its shadow-stack region */
    std::vector<uint32_t> saved;   /* per member: its __stack_pointer while suspended */
};

Switched& switched(Activation& a) {
    return *static_cast<Switched*>(a.user);
}

/* The coroutine switch the interleaving cases perform: a suspending
 * activation's __stack_pointers are saved, and the resumed one's are put back,
 * with every instance's stack fences on its native stack. */
void switching_suspend(int32_t id) {
    Activation& a = *warp_activations::find(id);
    switched(a).saved = stack_pointers(*g_ls);
    warp_activations::yield_to_driver(id);
    set_stack_pointers(*g_ls, switched(a).saved);
    point_stack_fences(*g_ls, a.fence);
}

/* Activations A, B and C of `spec` interleaved: start A, start B, finish A,
 * start C one level deeper, finish C, finish B. Without the switch, C's frames
 * land where B's suspended ones are, and the pointers B resumes with are C's
 * leftovers. Each activation gets a region of its own per module where the
 * link set's heap starts, and its shadow stacks start at the top of its
 * regions. Each later activation's native stack lies below the earlier ones,
 * so a fence left on another activation's stack traps. */
int interleave(const SetSpec& spec) {
    LinkSet ls;
    int rc = load_set(ls, spec);
    if (rc != 0) {
        return rc;
    }
    const uint32_t members = static_cast<uint32_t>(ls.members.size());
    const uint32_t base = (ls.heap_base + 15u) & ~15u;
    auto region_lo = [&](int32_t id, uint32_t member) {
        return base + (static_cast<uint32_t>(id) * members + member) * kRegion;
    };
    Activation acts[3];
    Switched state[3];
    for (int32_t i = 0; i < 3; ++i) {
        acts[i].id = i;
        acts[i].args = {i, 1000 * (i + 1), i == 2 ? 2 : 1};
        acts[i].stack_index = 2 - i;
        acts[i].user = &state[i];
        for (uint32_t k = 0; k < members; ++k) {
            state[i].regions.push_back(region_lo(i, k) + kRegion);
        }
    }
    const std::vector<uint32_t> outside = stack_pointers(ls);
    g_suspend = switching_suspend;
    warp_activations::Hooks hooks;
    hooks.before_call = [](Activation& a) {
        set_stack_pointers(*g_ls, switched(a).regions);
        point_stack_fences(*g_ls, a.fence);
    };
    warp_activations::configure(ls.members[0].wasm.get(), hooks);
    const char* step = "start A";
    bool ok = warp_activations::start(acts[0]);
    if (ok) {
        step = "start B";
        ok = warp_activations::start(acts[1]);
    }
    if (ok) {
        step = "finish A";
        ok = warp_activations::finish(acts[0]);
    }
    if (ok) {
        step = "start C";
        ok = warp_activations::start(acts[2]);
    }
    if (ok) {
        step = "finish C";
        ok = warp_activations::finish(acts[2]);
    }
    if (ok) {
        step = "finish B";
        ok = warp_activations::finish(acts[1]);
    }
    if (!ok) {
        std::fprintf(stderr, "  %s: %s: %s\n", spec.label, step, warp_activations::failure());
    }
    const int stale = warp_activations::reset();
    if (stale != 0) {
        std::fprintf(stderr,
                     "  %s: %d activation(s) never ended and keep their native stacks\n",
                     spec.label,
                     stale);
    }
    if (!ok || stale != 0) {
        return __LINE__;
    }
    set_stack_pointers(ls, outside);
    const char* names[] = {"A", "B", "C"};
    for (int32_t i = 0; i < 3; ++i) {
        if (!acts[i].done || !acts[i].error.empty() || acts[i].result != 0) {
            std::fprintf(stderr,
                         "  %s: %s %s, corrupted words per module (chain order) %#x%s%s\n",
                         spec.label,
                         names[i],
                         acts[i].done ? "ended" : "did not end",
                         static_cast<unsigned>(acts[i].result),
                         acts[i].error.empty() ? "" : ", threw: ",
                         acts[i].error.c_str());
            return __LINE__;
        }
        if (!frames_within(
                spec,
                i,
                [&](uint32_t member) { return region_lo(i, member); },
                [&](uint32_t member) { return region_lo(i, member) + kRegion; })) {
            return __LINE__;
        }
    }
    return 0;
}

/* --- Cases ----------------------------------------------------------------- */

/* Every module of a link set starts with its own __stack_pointer at the top of
 * its own region of the layout (doc 41 rule 3), and a call from main into a
 * library moves the library's pointer only: down into the library's region,
 * where the library's frame lies, while main's, which keeps no frame of its
 * own on the way, and every other library's stay. Afterwards each is where
 * it started. */
int probe_one_library(const SetSpec& spec, uint32_t probed, const char* prefix) {
    LinkSet ls;
    int rc = load_set(ls, spec);
    if (rc != 0) {
        return rc;
    }
    const std::vector<uint32_t> entry = stack_pointers(ls);
    for (size_t i = 0; i < ls.members.size(); ++i) {
        if (entry[i] != ls.plan[i].stack_high || ls.plan[i].stack_high <= ls.plan[i].stack_low) {
            std::fprintf(stderr,
                         "  %s: member %zu's __stack_pointer %#x, its region [%#x, %#x)\n",
                         spec.label,
                         i,
                         entry[i],
                         ls.plan[i].stack_low,
                         ls.plan[i].stack_high);
            return __LINE__;
        }
    }
    std::vector<uint32_t> inside;
    g_suspend = [&](int32_t) { inside = stack_pointers(ls); };
    int32_t bad =
        ls.members[0].wasm->callExportedFunctionWithName<1>(stack_fence(), "probe_lib", 3)[0].i32;
    if (bad != 0 || inside.size() != ls.members.size()) {
        return __LINE__;
    }
    for (size_t i = 0; i < ls.members.size(); ++i) {
        bool moved = inside[i] != entry[i];
        if (moved != (i == probed) ||
            (moved && (inside[i] < ls.plan[i].stack_low || inside[i] >= entry[i]))) {
            std::fprintf(stderr,
                         "  %s: member %zu's __stack_pointer %#x inside the call, %#x before\n",
                         spec.label,
                         i,
                         inside[i],
                         entry[i]);
            return __LINE__;
        }
    }
    SetSpec probe = {spec.label, {}, {{prefix, probed}}};
    if (!frames_within(
            probe,
            3,
            [&](uint32_t member) { return ls.plan[member].stack_low; },
            [&](uint32_t member) { return ls.plan[member].stack_high; })) {
        return __LINE__;
    }
    return stack_pointers(ls) == entry ? 0 : __LINE__;
}

int test_a_library_call_moves_only_the_library_stack_pointer(void) {
    return probe_one_library(k_pair, 1u, "b");
}

int test_a_call_through_two_libraries_moves_only_the_first_library_stack_pointer(void) {
    return probe_one_library(k_chain, 1u, "a");
}

/* The single-invocation model §52 builds on: an activation suspended in a host
 * import that re-enters the same link set on the same native stack, and
 * returns, is a nested call. The nested activation's frames lie below the
 * outer one's on every module's shadow stack (LIFO), both find their frames
 * intact, and every __stack_pointer is back where it started. */
int nested_reentry(const SetSpec& spec) {
    LinkSet ls;
    int rc = load_set(ls, spec);
    if (rc != 0) {
        return rc;
    }
    const std::vector<uint32_t> entry = stack_pointers(ls);
    std::vector<uint32_t> outer_sp;
    std::vector<uint32_t> nested_sp;
    int32_t nested = -1;
    g_suspend = [&](int32_t id) {
        if (id == 0) {
            outer_sp = stack_pointers(ls);
            nested =
                ls.members[0]
                    .wasm->callExportedFunctionWithName<1>(stack_fence(), "task", 1, 2000, 2)[0]
                    .i32;
        } else {
            nested_sp = stack_pointers(ls);
        }
    };
    int32_t outer = ls.members[0]
                        .wasm->callExportedFunctionWithName<1>(stack_fence(), "task", 0, 1000, 2)[0]
                        .i32;
    if (outer != 0 || nested != 0) {
        std::fprintf(stderr,
                     "  %s: corrupted words per module (chain order): outer %#x, nested %#x\n",
                     spec.label,
                     static_cast<unsigned>(outer),
                     static_cast<unsigned>(nested));
        return __LINE__;
    }
    for (size_t i = 0; i < ls.members.size(); ++i) {
        if (!(nested_sp[i] < outer_sp[i] && outer_sp[i] < entry[i])) {
            std::fprintf(stderr,
                         "  %s: member %zu's __stack_pointer %#x, outer %#x, nested %#x\n",
                         spec.label,
                         i,
                         entry[i],
                         outer_sp[i],
                         nested_sp[i]);
            return __LINE__;
        }
    }
    for (const Frames& f : spec.frames) {
        Member& m = ls.members[f.member];
        uint32_t outer_lo = call_u32(m, (std::string(f.prefix) + "_frame_lo").c_str(), 0);
        uint32_t nested_hi = call_u32(m, (std::string(f.prefix) + "_frame_hi").c_str(), 1);
        if (nested_hi > outer_lo) {
            std::fprintf(stderr,
                         "  %s: nested %s frames end at %#x, above the outer ones at %#x\n",
                         spec.label,
                         f.prefix,
                         nested_hi,
                         outer_lo);
            return __LINE__;
        }
    }
    return stack_pointers(ls) == entry ? 0 : __LINE__;
}

int test_nested_reentry_in_one_module_keeps_frames_lifo(void) {
    return nested_reentry(k_solo);
}

int test_nested_reentry_through_two_libraries_keeps_frames_lifo(void) {
    return nested_reentry(k_chain);
}

/* Interleaved activations keep every frame intact when each has a
 * shadow-stack region of its own in EVERY module of the link set and the
 * switch carries every member's __stack_pointer and both stack fences of
 * every instance; their frames lie in their own regions. */
int test_interleaved_activations_of_one_module_keep_their_frames(void) {
    return interleave(k_solo);
}

/* A fixed-layout main module's __stack_pointer is the global it defines and
 * exports. Each activation calls from it into libb and back. */
int test_interleaved_activations_of_a_fixed_layout_main_module_keep_their_frames(void) {
    return interleave(k_fixed);
}

int test_interleaved_activations_across_a_library_keep_their_frames(void) {
    return interleave(k_pair);
}

int test_interleaved_activations_across_two_libraries_keep_their_frames(void) {
    return interleave(k_chain);
}

/* --- The stack-pointer bound ------------------------------------------------ */

/* A module whose __stack_pointer the bound cases set: member `member` of
 * `spec`, whose exports `set_sp`(value) execute one global.set of it and
 * `deep`(id, seed, depth) build `depth` frames on it. */
struct Subject {
    const SetSpec* spec;
    uint32_t member;
    const char* set_sp;
    const char* deep;
};

/* An imported env.__stack_pointer of a position-independent main module and
 * of a library, of the library under a fixed-layout main module too, and the
 * defined one a fixed-layout main module exports. */
const Subject k_solo_sp = {&k_solo, 0u, "s_set_sp", "deep"};
const Subject k_fixed_sp = {&k_fixed, 0u, "m_set_sp", "deep"};
const Subject k_fixed_library_sp = {&k_fixed, 1u, "b_set_sp", "b_deep"};
const Subject k_library_sp = {&k_pair, 1u, "b_set_sp", "b_deep"};

/* How far below the top of the member's own shadow stack the bound cases
 * install the bound: room for a few frames above it in every fixture's
 * 16 KiB stack. */
constexpr uint32_t kBoundBelowTop = 8192u;

/* Installs `bound` as member `member`'s Basedata::FromEnd::shadowStackLow. */
void set_shadow_stack_low(const LinkSet& ls, uint32_t member, uint32_t bound) {
    std::memcpy(
        warp_link_set::basedata_field(ls.members[member], Basedata::FromEnd::shadowStackLow),
        &bound,
        sizeof bound);
}

/* The trap code `call` ended with, or 0 when it returned. */
uint32_t trap_of(const std::function<void()>& call) {
    try {
        call();
    } catch (const vb::TrapException& trap) {
        return static_cast<uint32_t>(trap.getTrapCode());
    }
    return 0u;
}

/* Calls the subject's set_sp(value), one global.set of its __stack_pointer.
 * Returns the trap code it ended with, or 0 when it returned. */
uint32_t set_sp_trap(const LinkSet& ls, const Subject& sub, uint32_t value) {
    return trap_of([&] {
        ls.members[sub.member].wasm->callExportedFunctionWithName<0>(
            stack_fence(), sub.set_sp, static_cast<int32_t>(value));
    });
}

/* Loads the subject's link set and finds its __stack_pointer cell; the top of
 * its own shadow stack is the value the cell holds after the load. */
int load_subject(LinkSet& ls, const Subject& sub, uint32_t*& cell, uint32_t& top) {
    int rc = load_set(ls, *sub.spec);
    if (rc != 0) {
        return rc;
    }
    cell = warp_link_set::stack_pointer_cell(ls.members[sub.member]);
    if (cell == nullptr) {
        std::fprintf(
            stderr, "  %s member %u: no __stack_pointer cell\n", sub.spec->label, sub.member);
        return __LINE__;
    }
    top = *cell;
    if (top <= kBoundBelowTop) {
        std::fprintf(stderr, "  %s: __stack_pointer %#x after the load\n", sub.spec->label, top);
        return __LINE__;
    }
    return 0;
}

/* A global.set of a link-set member's __stack_pointer to a value below the
 * instance's non-zero bound traps with TrapCode::SHADOW_STACK_OVERFLOW. */
int stack_pointer_set_below_the_bound_traps(const Subject& sub) {
    LinkSet ls;
    uint32_t* cell = nullptr;
    uint32_t top = 0;
    int rc = load_subject(ls, sub, cell, top);
    if (rc != 0) {
        return rc;
    }
    const uint32_t bound = top - kBoundBelowTop;
    set_shadow_stack_low(ls, sub.member, bound);
    const uint32_t expected = static_cast<uint32_t>(vb::TrapCode::SHADOW_STACK_OVERFLOW);
    for (uint32_t below : {bound - 16u, bound - 1u, 0u}) {
        const uint32_t code = set_sp_trap(ls, sub, below);
        if (code != expected) {
            std::fprintf(stderr,
                         "  %s: __stack_pointer set to %#x below the bound %#x: trap code %u, "
                         "not %u\n",
                         sub.spec->label,
                         below,
                         bound,
                         code,
                         expected);
            return __LINE__;
        }
    }
    return 0;
}

/* A global.set of __stack_pointer to the bound or above it does not trap, and
 * stores the value; frames of a whole call stay above the bound, and their
 * epilogues write __stack_pointer back to where it started. */
int stack_pointer_set_at_or_above_the_bound_does_not_trap(const Subject& sub) {
    LinkSet ls;
    uint32_t* cell = nullptr;
    uint32_t top = 0;
    int rc = load_subject(ls, sub, cell, top);
    if (rc != 0) {
        return rc;
    }
    const uint32_t bound = top - kBoundBelowTop;
    set_shadow_stack_low(ls, sub.member, bound);
    for (uint32_t value : {bound, bound + 16u, top}) {
        const uint32_t code = set_sp_trap(ls, sub, value);
        if (code != 0u || *cell != value) {
            std::fprintf(stderr,
                         "  %s: __stack_pointer set to %#x, bound %#x: trap code %u, cell %#x\n",
                         sub.spec->label,
                         value,
                         bound,
                         code,
                         *cell);
            return __LINE__;
        }
    }
    *cell = top;
    const int32_t bad =
        ls.members[sub.member]
            .wasm->callExportedFunctionWithName<1>(stack_fence(), sub.deep, 0, 1000, 4)[0]
            .i32;
    if (bad != 0 || *cell != top) {
        return __LINE__;
    }
    return 0;
}

/* With no bound (0), no value of __stack_pointer traps. */
int stack_pointer_set_with_no_bound_never_traps(const Subject& sub) {
    LinkSet ls;
    uint32_t* cell = nullptr;
    uint32_t top = 0;
    int rc = load_subject(ls, sub, cell, top);
    if (rc != 0) {
        return rc;
    }
    set_shadow_stack_low(ls, sub.member, 0u);
    for (uint32_t value : {0u, 16u, top - kBoundBelowTop - 16u, top}) {
        const uint32_t code = set_sp_trap(ls, sub, value);
        if (code != 0u || *cell != value) {
            std::fprintf(stderr,
                         "  %s: __stack_pointer set to %#x with no bound: trap code %u, cell "
                         "%#x\n",
                         sub.spec->label,
                         value,
                         code,
                         *cell);
            return __LINE__;
        }
    }
    return 0;
}

/* Frames of a call that start just above the bound and go deeper than it
 * trap with TrapCode::SHADOW_STACK_OVERFLOW in that call: the prologue that
 * moves __stack_pointer below the bound is checked. */
int frames_below_the_bound_trap(const Subject& sub) {
    LinkSet ls;
    uint32_t* cell = nullptr;
    uint32_t top = 0;
    int rc = load_subject(ls, sub, cell, top);
    if (rc != 0) {
        return rc;
    }
    const uint32_t bound = top - kBoundBelowTop;
    set_shadow_stack_low(ls, sub.member, bound);
    *cell = bound + 32u;
    const uint32_t code = trap_of([&] {
        ls.members[sub.member].wasm->callExportedFunctionWithName<1>(
            stack_fence(), sub.deep, 0, 1000, 4);
    });
    const uint32_t expected = static_cast<uint32_t>(vb::TrapCode::SHADOW_STACK_OVERFLOW);
    if (code != expected) {
        std::fprintf(stderr,
                     "  %s: 4 levels of %s from %#x, bound %#x: trap code %u, not %u\n",
                     sub.spec->label,
                     sub.deep,
                     bound + 32u,
                     bound,
                     code,
                     expected);
        return __LINE__;
    }
    return 0;
}

/* Regression: #1131 -- an activation's frames ran below its shadow-stack
 * region into a neighbour's, because nothing bounded __stack_pointer. A
 * position-independent main module's imported __stack_pointer. */
int test_a_stack_pointer_set_below_the_bound_traps(void) {
    return stack_pointer_set_below_the_bound_traps(k_solo_sp);
}

int test_a_stack_pointer_set_at_or_above_the_bound_does_not_trap(void) {
    return stack_pointer_set_at_or_above_the_bound_does_not_trap(k_solo_sp);
}

int test_a_stack_pointer_set_with_no_bound_never_traps(void) {
    return stack_pointer_set_with_no_bound_never_traps(k_solo_sp);
}

int test_frames_below_the_bound_trap(void) {
    return frames_below_the_bound_trap(k_solo_sp);
}

/* Regression: #1131 -- a fixed-layout main module defines its __stack_pointer
 * and exports it instead of importing it; its frames were not bounded. */
int test_a_defined_stack_pointer_set_below_the_bound_traps(void) {
    return stack_pointer_set_below_the_bound_traps(k_fixed_sp);
}

int test_a_defined_stack_pointer_set_at_or_above_the_bound_does_not_trap(void) {
    return stack_pointer_set_at_or_above_the_bound_does_not_trap(k_fixed_sp);
}

int test_a_defined_stack_pointer_set_with_no_bound_never_traps(void) {
    return stack_pointer_set_with_no_bound_never_traps(k_fixed_sp);
}

int test_frames_below_the_bound_trap_in_a_fixed_layout_main_module(void) {
    return frames_below_the_bound_trap(k_fixed_sp);
}

/* A library's imported __stack_pointer is bounded by its own instance's
 * bound. */
int test_a_library_stack_pointer_set_below_the_bound_traps(void) {
    return stack_pointer_set_below_the_bound_traps(k_library_sp);
}

int test_frames_below_the_bound_trap_in_a_library(void) {
    return frames_below_the_bound_trap(k_library_sp);
}

/* The library of a fixed-layout main module, laid out in its library region,
 * is bounded like any library. */
int test_frames_below_the_bound_trap_in_the_library_of_a_fixed_layout_main_module(void) {
    return frames_below_the_bound_trap(k_fixed_library_sp);
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::fprintf(stderr, "usage: %s fixture-dir\n", argv[0]);
        return 2;
    }
    g_dir = argv[1];
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_a_library_call_moves_only_the_library_stack_pointer),
        WASMOS_TEST_CASE(
            test_a_call_through_two_libraries_moves_only_the_first_library_stack_pointer),
        WASMOS_TEST_CASE(test_nested_reentry_in_one_module_keeps_frames_lifo),
        WASMOS_TEST_CASE(test_nested_reentry_through_two_libraries_keeps_frames_lifo),
        WASMOS_TEST_CASE(test_interleaved_activations_of_one_module_keep_their_frames),
        WASMOS_TEST_CASE(
            test_interleaved_activations_of_a_fixed_layout_main_module_keep_their_frames),
        WASMOS_TEST_CASE(test_interleaved_activations_across_a_library_keep_their_frames),
        WASMOS_TEST_CASE(test_interleaved_activations_across_two_libraries_keep_their_frames),
        WASMOS_TEST_CASE(test_a_stack_pointer_set_below_the_bound_traps),
        WASMOS_TEST_CASE(test_a_stack_pointer_set_at_or_above_the_bound_does_not_trap),
        WASMOS_TEST_CASE(test_a_stack_pointer_set_with_no_bound_never_traps),
        WASMOS_TEST_CASE(test_frames_below_the_bound_trap),
        WASMOS_TEST_CASE(test_a_defined_stack_pointer_set_below_the_bound_traps),
        WASMOS_TEST_CASE(test_a_defined_stack_pointer_set_at_or_above_the_bound_does_not_trap),
        WASMOS_TEST_CASE(test_a_defined_stack_pointer_set_with_no_bound_never_traps),
        WASMOS_TEST_CASE(test_frames_below_the_bound_trap_in_a_fixed_layout_main_module),
        WASMOS_TEST_CASE(test_a_library_stack_pointer_set_below_the_bound_traps),
        WASMOS_TEST_CASE(test_frames_below_the_bound_trap_in_a_library),
        WASMOS_TEST_CASE(
            test_frames_below_the_bound_trap_in_the_library_of_a_fixed_layout_main_module),
    };
    warp_link_set::init_environment();
    warp_link_set::set_host_imports(k_host_imports,
                                    sizeof(k_host_imports) / sizeof(k_host_imports[0]));
    int rc = 1;
    try {
        rc = wasmos_test_run_all(cases, static_cast<int>(sizeof(cases) / sizeof(cases[0])));
    } catch (const std::exception& error) {
        std::fprintf(stderr, "test_warp_interleave: WARP threw: %s\n", error.what());
        rc = 1;
    }
    vb::WasmModule::destroyEnvironment();
    return rc;
}
