/* Acceptance tests of the coroutine switcher of WARP link sets
 * (src/kernel/warp/activation.h; docs/architecture/32, §52; #204): green-thread
 * activations that switch ONLY through warp_activation_enter and
 * warp_activation_leave, on host WARP and the link-set loader of
 * warp_link_set.hpp.
 *
 * Every activation runs on a native stack of its own (warp_activations.hpp)
 * and has a shadow-stack region of its own in every module. It enters the
 * switcher on its native stack before its export call and after every resume,
 * and leaves it before it suspends and after its call returned or trapped.
 * What the switch has to carry is test_warp_interleave's subject; here the
 * switcher carries it.
 *
 * A missing switch lets a trap of one activation unwind onto another's native
 * stack, which can end the process, so every case runs in a child process of its
 * own: the parent names the case's phase when the child ended, and how. A case
 * passes when its child exits 0. argv[1] is the fixture directory
 * (tests/unit/fixtures/interleave). Each case returns 0 to pass or __LINE__
 * to fail (test_shuffle.h). */
#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "src/WasmModule/WasmModule.hpp"
#include "src/core/common/TrapCode.hpp"

#include "warp/activation.h"
#include "warp_activations.hpp"
#include "warp_link_set.hpp"

#include "test_shuffle.h"

namespace {

using warp_activations::Activation;
using warp_link_set::File;
using warp_link_set::LinkSet;
using warp_link_set::Member;
using warp_link_set::stack_fence;

std::string g_dir;

/* Shadow stack a module gets from the layout, and how long a case's child may
 * take. */
constexpr uint32_t kModuleStack = 16u * 1024u;
constexpr int kChildSeconds = 10;

/* The activations' regions as activation.h has them: each kRegion bytes from
 * a stack_low aligned to kPage, with a kGap-byte guard gap below it that no
 * region overlaps and a switcher may protect. Up to kSlots activations of up
 * to kMembers modules each have regions in the link set's kPages pages; every
 * fixture frame is under 100 bytes. */
constexpr uint32_t kPage = WARP_ACTIVATION_PAGE;
constexpr uint32_t kRegion = kPage;
constexpr uint32_t kGap = kPage;
constexpr uint32_t kSlots = 3u;
constexpr uint32_t kMembers = 3u;
constexpr uint32_t kPages = 32u;

/* --- Child processes ------------------------------------------------------- */

/* Written by a case's child, read by the parent once the child ended: the
 * phase the child is in, and the first failure it found. */
struct Report {
    char phase[128];
    char failure[512];
};

Report* g_report = nullptr;

void phase(const char* text) {
    std::snprintf(g_report->phase, sizeof g_report->phase, "%s", text);
}

void fail(const char* format, ...) __attribute__((format(printf, 1, 2)));

void fail(const char* format, ...) {
    if (g_report->failure[0] != '\0') {
        return;
    }
    va_list ap;
    va_start(ap, format);
    std::vsnprintf(g_report->failure, sizeof g_report->failure, format, ap);
    va_end(ap);
}

/* Runs `body` in a child process and reports how it ended. The parent has no
 * threads of its own (test_shuffle's watchdog is SIGALRM), so the child is a
 * full copy of the suite. */
int isolated(const char* label, const std::function<int()>& body) {
    std::memset(g_report, 0, sizeof *g_report);
    phase("loading the link set");
    std::fflush(nullptr);
    pid_t pid = fork();
    if (pid < 0) {
        std::fprintf(stderr, "  %s: fork: %s\n", label, std::strerror(errno));
        return __LINE__;
    }
    if (pid == 0) {
        int rc = body();
        std::fflush(nullptr);
        _exit(rc == 0 ? 0 : 1);
    }
    int status = 0;
    pid_t done = 0;
    for (int ms = 0; ms < kChildSeconds * 1000; ms += 10) {
        done = waitpid(pid, &status, WNOHANG);
        if (done < 0 && errno == EINTR) {
            done = 0;
            continue;
        }
        if (done != 0) {
            break;
        }
        const struct timespec tick = {0, 10 * 1000 * 1000};
        nanosleep(&tick, nullptr);
    }
    if (done < 0) {
        std::fprintf(stderr,
                     "  %s: waitpid: %s; the child's end is unknown, in phase \"%s\"\n",
                     label,
                     std::strerror(errno),
                     g_report->phase);
        return __LINE__;
    }
    if (done == 0) {
        kill(pid, SIGKILL);
        waitpid(pid, &status, 0);
        std::fprintf(stderr,
                     "  %s: did not end within %d s, in phase \"%s\"\n",
                     label,
                     kChildSeconds,
                     g_report->phase);
        return __LINE__;
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        return 0;
    }
    if (WIFSIGNALED(status)) {
        std::fprintf(stderr,
                     "  %s: died of signal %d (%s) in phase \"%s\"%s%s\n",
                     label,
                     WTERMSIG(status),
                     strsignal(WTERMSIG(status)),
                     g_report->phase,
                     g_report->failure[0] ? "; " : "",
                     g_report->failure);
    } else {
        std::fprintf(stderr,
                     "  %s: failed in phase \"%s\": %s\n",
                     label,
                     g_report->phase,
                     g_report->failure);
    }
    return __LINE__;
}

/* --- The link sets --------------------------------------------------------- */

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

/* An activation of the running case and its switcher state. */
struct Coroutine {
    Activation run;
    std::vector<warp_activation_member_t> members;
    warp_activation_t act = {};
    uint32_t slot = 0; /* which of the kSlots region sets it has */
    /* Member 0's __stack_pointer right after its first warp_activation_enter;
     * with require_fresh_entry, the child ends there unless that is the top
     * of its region. */
    uint32_t entry_stack_pointer = 0;
    bool require_fresh_entry = false;
    /* An export call outside every activation: it runs and suspends on its
     * own native stack like an activation, but never enters the switcher. */
    bool outside = false;
};

Coroutine& coroutine(int32_t id) {
    return *static_cast<Coroutine*>(warp_activations::find(id)->user);
}

void host_suspend(uint8_t const* params, uint8_t* results, void* ctx) {
    static_cast<void>(results);
    static_cast<void>(ctx);
    int32_t id = 0;
    std::memcpy(&id, params, sizeof id);
    Coroutine& c = coroutine(id);
    if (c.outside) {
        warp_activations::yield_to_driver(id);
        return;
    }
    warp_activation_leave(&c.act);
    warp_activations::yield_to_driver(id);
    warp_activation_enter(&c.act);
}

const warp_link_set::HostImport k_host_imports[] = {{"env", "suspend", "(i)", &host_suspend}};

/* The first byte at or above the start of the link set's heap aligned to
 * kPage: where the activations' regions and gaps start. */
uint32_t regions_base(const LinkSet& ls) {
    return (ls.heap_base + kPage - 1u) & ~(kPage - 1u);
}

/* stack_low of slot `slot`'s region in member `member`: the regions follow
 * each other upwards, slot by slot and member by member within a slot, each
 * above a guard gap of its own. */
uint32_t region_low(const LinkSet& ls, uint32_t slot, uint32_t member) {
    const uint32_t index = slot * static_cast<uint32_t>(ls.members.size()) + member;
    return regions_base(ls) + index * (kGap + kRegion) + kGap;
}

/* On the activation's native stack, right before its export call: its
 * regions, one per member, and its native stack fence go to the switcher. */
void enter_first(Activation& a) {
    Coroutine& c = *static_cast<Coroutine*>(a.user);
    if (c.outside) {
        return;
    }
    c.members.assign(g_ls->members.size(), warp_activation_member_t{});
    for (size_t k = 0; k < g_ls->members.size(); ++k) {
        warp_activation_member_t& m = c.members[k];
        m.linmem = g_ls->members[k].wasm->getLinearMemoryRegion(0u, 0u);
        m.stack_pointer = warp_link_set::stack_pointer_cell(g_ls->members[k]);
        m.stack_low = region_low(*g_ls, c.slot, static_cast<uint32_t>(k));
        m.stack_high = m.stack_low + kRegion;
    }
    warp_activation_init(
        &c.act, c.members.data(), static_cast<uint32_t>(c.members.size()), a.fence);
    warp_activation_enter(&c.act);
    c.entry_stack_pointer = c.members[0].stack_pointer ? *c.members[0].stack_pointer : 0u;
    if (c.require_fresh_entry && c.entry_stack_pointer != c.members[0].stack_high) {
        fail("activation %d entered with __stack_pointer %#x, not the top of its region [%#x, "
             "%#x): warp_activation_enter does not install it (#1129)",
             static_cast<int>(a.id),
             c.entry_stack_pointer,
             c.members[0].stack_low,
             c.members[0].stack_high);
        std::fflush(nullptr);
        _exit(1);
    }
}

void leave_last(Activation& a) {
    Coroutine& c = *static_cast<Coroutine*>(a.user);
    if (!c.outside) {
        warp_activation_leave(&c.act);
    }
}

/* Loads `spec` in the child and makes its member 0 the default entry. */
int load_set(LinkSet& ls, const SetSpec& spec) {
    int rc = warp_link_set::load(ls, g_dir, spec.files, kPages, kModuleStack);
    if (rc != 0) {
        fail("loading %s failed at line %d", spec.label, rc);
        return rc;
    }
    if (ls.members.size() > kMembers ||
        static_cast<uint64_t>(region_low(ls, kSlots - 1u, kMembers - 1u)) + kRegion >
            static_cast<uint64_t>(ls.pages) * kPage) {
        fail("%s: %u slots of regions do not fit in %u pages above %#x",
             spec.label,
             kSlots,
             ls.pages,
             regions_base(ls));
        return __LINE__;
    }
    g_ls = &ls;
    warp_activations::Hooks hooks;
    hooks.before_call = enter_first;
    hooks.after_call = leave_last;
    warp_activations::configure(ls.members[0].wasm.get(), hooks);
    return 0;
}

/* Activation `id` of the running case on native stack `stack`, calling
 * `entry`(args) in member 0 unless `module` names another instance; its
 * regions are slot `slot` (region_low). */
void setup(Coroutine& c, int32_t id, int stack, const char* entry, std::vector<int32_t> args,
           uint32_t slot) {
    c.run.id = id;
    c.run.entry = entry;
    c.run.args = std::move(args);
    c.run.stack_index = stack;
    c.run.user = &c;
    c.slot = slot;
}

/* start and finish of the scheduler in phase `what`; a switch that fails
 * records the scheduler's failure. */
bool start(Coroutine& c, const char* what) {
    phase(what);
    if (!warp_activations::start(c.run)) {
        fail("%s", warp_activations::failure());
        return false;
    }
    return true;
}

bool finish(Coroutine& c, const char* what) {
    phase(what);
    if (!warp_activations::finish(c.run)) {
        fail("%s", warp_activations::failure());
        return false;
    }
    return true;
}

/* Whether activation `c` ended with `result` and no trap or exception. */
bool ended_clean(const Coroutine& c, const char* name) {
    const Activation& a = c.run;
    if (a.done && !a.trapped && a.error.empty() && a.result == 0) {
        return true;
    }
    fail("%s %s with result %#x%s%s",
         name,
         a.done ? "ended" : "did not end",
         static_cast<unsigned>(a.result),
         a.error.empty() ? "" : ", threw: ",
         a.error.c_str());
    return false;
}

/* Whether activation `c` ended in a WARP trap with `code`. */
bool ended_trapped(const Coroutine& c, const char* name, vb::TrapCode code) {
    const Activation& a = c.run;
    if (a.done && a.trapped && a.trap_code == static_cast<uint32_t>(code)) {
        return true;
    }
    fail("%s %s, trapped %d (code %u), result %#x%s%s; expected a trap with code %u",
         name,
         a.done ? "ended" : "did not end",
         a.trapped ? 1 : 0,
         a.trap_code,
         static_cast<unsigned>(a.result),
         a.error.empty() ? "" : ", threw: ",
         a.error.c_str(),
         static_cast<unsigned>(code));
    return false;
}

uint32_t call_u32(Member& m, const char* name, int32_t arg) {
    return static_cast<uint32_t>(
        m.wasm->callExportedFunctionWithName<1>(stack_fence(), name, arg)[0].i32);
}

/* Whether activation `c`'s frames in every module of `spec` lie in its own
 * regions. */
bool frames_within(const SetSpec& spec, const Coroutine& c, const char* name) {
    for (const Frames& f : spec.frames) {
        Member& m = g_ls->members[f.member];
        uint32_t lo = call_u32(m, (std::string(f.prefix) + "_frame_lo").c_str(), c.run.id);
        uint32_t hi = call_u32(m, (std::string(f.prefix) + "_frame_hi").c_str(), c.run.id);
        const warp_activation_member_t& r = c.members[f.member];
        if (lo < r.stack_low || hi > r.stack_high || lo >= hi) {
            fail("%s's %s frames [%#x, %#x) outside its region [%#x, %#x)",
                 name,
                 f.prefix,
                 lo,
                 hi,
                 r.stack_low,
                 r.stack_high);
            return false;
        }
    }
    return true;
}

/* --- Cases ----------------------------------------------------------------- */

/* An activation entered while another is suspended, on a native stack below
 * the suspended one's, reaches the host and suspends; both end intact
 * (#1129: nativeStackFence). */
int test_an_activation_entered_below_a_suspended_one_reaches_the_host(void) {
    return isolated(__func__, [] {
        LinkSet ls;
        if (load_set(ls, k_solo) != 0) {
            return __LINE__;
        }
        Coroutine a;
        Coroutine b;
        setup(a, 0, 2, "task", {0, 1000, 1}, 0);
        setup(b, 1, 1, "task", {1, 2000, 1}, 1);
        if (!start(a, "start A on the highest stack") || !start(b, "start B below A")) {
            return __LINE__;
        }
        if (!finish(a, "finish A") || !finish(b, "finish B")) {
            return __LINE__;
        }
        return ended_clean(a, "A") && ended_clean(b, "B") ? 0 : __LINE__;
    });
}

/* An activation resumed after a later one entered on a native stack above its
 * own runs to its end on its own stack (#1129: stackFence). */
int test_an_activation_resumed_below_a_later_one_runs_to_its_end(void) {
    return isolated(__func__, [] {
        LinkSet ls;
        if (load_set(ls, k_solo) != 0) {
            return __LINE__;
        }
        Coroutine a;
        Coroutine b;
        setup(a, 0, 0, "task", {0, 1000, 1}, 0);
        setup(b, 1, 1, "task", {1, 2000, 1}, 1);
        if (!start(a, "start A on the lowest stack") || !start(b, "start B above A")) {
            return __LINE__;
        }
        if (!finish(a, "finish A") || !finish(b, "finish B")) {
            return __LINE__;
        }
        return ended_clean(a, "A") && ended_clean(b, "B") ? 0 : __LINE__;
    });
}

/* Activations A, B and C of `spec`: start A, start B, finish A, start C one
 * level deeper, finish C, finish B, each later one on a native stack below the
 * earlier ones. Every frame stays intact and in its activation's regions
 * (#1129). */
int interleave(const char* label, const SetSpec& spec) {
    return isolated(label, [&spec] {
        LinkSet ls;
        if (load_set(ls, spec) != 0) {
            return __LINE__;
        }
        Coroutine c[3];
        setup(c[0], 0, 2, "task", {0, 1000, 1}, 0);
        setup(c[1], 1, 1, "task", {1, 2000, 1}, 1);
        setup(c[2], 2, 0, "task", {2, 3000, 2}, 2);
        if (!start(c[0], "start A") || !start(c[1], "start B")) {
            return __LINE__;
        }
        if (!finish(c[0], "finish A") || !start(c[2], "start C") || !finish(c[2], "finish C") ||
            !finish(c[1], "finish B")) {
            return __LINE__;
        }
        phase("check");
        const char* names[] = {"A", "B", "C"};
        for (int i = 0; i < 3; ++i) {
            if (!ended_clean(c[i], names[i]) || !frames_within(spec, c[i], names[i])) {
                return __LINE__;
            }
        }
        return 0;
    });
}

int test_interleaved_activations_of_one_module_keep_their_frames(void) {
    return interleave(__func__, k_solo);
}

/* A fixed-layout main module's __stack_pointer is the global it defines and
 * exports. Each activation calls from it into libb and back. */
int test_interleaved_activations_of_a_fixed_layout_main_module_keep_their_frames(void) {
    return interleave(__func__, k_fixed);
}

int test_interleaved_activations_across_a_library_keep_their_frames(void) {
    return interleave(__func__, k_pair);
}

int test_interleaved_activations_across_two_libraries_keep_their_frames(void) {
    return interleave(__func__, k_chain);
}

/* A trap in activation B while A is suspended ends B's call with the trap; A
 * resumes and ends intact (#1130). B's native stack lies above A's. */
int test_a_trap_while_another_activation_is_suspended_is_reported_to_its_own_call(void) {
    return isolated(__func__, [] {
        LinkSet ls;
        if (load_set(ls, k_solo) != 0) {
            return __LINE__;
        }
        Coroutine a;
        Coroutine b;
        setup(a, 0, 0, "task", {0, 1000, 1}, 0);
        setup(b, 1, 1, "boom", {1, 0}, 1);
        if (!start(a, "start A") || !start(b, "start B, which traps at once")) {
            return __LINE__;
        }
        if (!ended_trapped(b, "B", vb::TrapCode::UNREACHABLE)) {
            return __LINE__;
        }
        if (!finish(a, "finish A")) {
            return __LINE__;
        }
        return ended_clean(a, "A") ? 0 : __LINE__;
    });
}

/* The same through a library: A is suspended in main's callback below libb,
 * and B enters libb itself and traps there. */
int test_a_trap_in_a_library_while_another_activation_is_suspended_in_it_is_reported_to_its_own_call(
    void) {
    return isolated(__func__, [] {
        LinkSet ls;
        if (load_set(ls, k_chain) != 0) {
            return __LINE__;
        }
        Coroutine a;
        Coroutine b;
        setup(a, 0, 0, "task", {0, 1000, 1}, 0);
        setup(b, 1, 1, "b_boom", {1, 0}, 1);
        b.run.module = ls.members[2].wasm.get();
        if (!start(a, "start A") || !start(b, "start B in libb, which traps at once")) {
            return __LINE__;
        }
        if (!ended_trapped(b, "B", vb::TrapCode::UNREACHABLE)) {
            return __LINE__;
        }
        if (!finish(a, "finish A")) {
            return __LINE__;
        }
        return ended_clean(a, "A") ? 0 : __LINE__;
    });
}

/* A trap in activation B after A, which entered the instance first, has
 * returned ends B's call with the trap (#1130). A calls nothing after its
 * suspension. */
int test_a_trap_after_the_first_activation_returned_is_reported_to_its_own_call(void) {
    return isolated(__func__, [] {
        LinkSet ls;
        if (load_set(ls, k_solo) != 0) {
            return __LINE__;
        }
        Coroutine a;
        Coroutine b;
        setup(a, 0, 0, "pause", {0}, 0);
        setup(b, 1, 1, "boom", {1, 1}, 1);
        if (!start(a, "start A") || !start(b, "start B, which suspends before it traps")) {
            return __LINE__;
        }
        if (!finish(a, "finish A") || !ended_clean(a, "A") || !finish(b, "resume B, which traps")) {
            return __LINE__;
        }
        return ended_trapped(b, "B", vb::TrapCode::UNREACHABLE) ? 0 : __LINE__;
    });
}

/* An export call outside every activation, made while activation A is
 * suspended, builds its frames on the module's own shadow stack and not in
 * A's region: warp_activation_leave puts back the __stack_pointer the module
 * had outside every activation. A resumes with its frames intact (#1129). */
int test_a_call_outside_every_activation_keeps_off_a_suspended_ones_region(void) {
    return isolated(__func__, [] {
        LinkSet ls;
        if (load_set(ls, k_solo) != 0) {
            return __LINE__;
        }
        Member& m = ls.members[0];
        uint32_t* cell = warp_link_set::stack_pointer_cell(m);
        const uint32_t outside = *cell;
        Coroutine a;
        setup(a, 0, 0, "task", {0, 1000, 2}, 0u);
        if (!start(a, "start A")) {
            return __LINE__;
        }
        phase("call deep outside every activation while A is suspended");
        if (*cell != outside) {
            fail("A suspended and left __stack_pointer at %#x, in its region [%#x, %#x), not "
                 "at %#x, its value outside every activation",
                 *cell,
                 a.members[0].stack_low,
                 a.members[0].stack_high,
                 outside);
        }
        m.wasm->callExportedFunctionWithName<1>(stack_fence(), "deep", 5, 9000, 3);
        const uint32_t lo = call_u32(m, "s_frame_lo", 5);
        const uint32_t hi = call_u32(m, "s_frame_hi", 5);
        if (lo < a.members[0].stack_high && hi > a.members[0].stack_low) {
            fail("frames [%#x, %#x) of a call outside every activation lie in suspended A's "
                 "region [%#x, %#x)",
                 lo,
                 hi,
                 a.members[0].stack_low,
                 a.members[0].stack_high);
        }
        if (!finish(a, "finish A")) {
            return __LINE__;
        }
        return ended_clean(a, "A") && frames_within(k_solo, a, "A") && g_report->failure[0] == '\0'
                   ? 0
                   : __LINE__;
    });
}

/* Once an activation suspended with frames in every module of a link set,
 * every member's __stack_pointer is back at its value outside every
 * activation (#1129). */
int test_a_suspended_activation_puts_back_every_members_stack_pointer(void) {
    return isolated(__func__, [] {
        LinkSet ls;
        if (load_set(ls, k_chain) != 0) {
            return __LINE__;
        }
        std::vector<uint32_t> outside;
        for (const Member& m : ls.members) {
            outside.push_back(*warp_link_set::stack_pointer_cell(m));
        }
        Coroutine a;
        setup(a, 0, 0, "task", {0, 1000, 2}, 0u);
        if (!start(a, "start A")) {
            return __LINE__;
        }
        phase("check every member's __stack_pointer while A is suspended");
        for (size_t k = 0; k < ls.members.size(); ++k) {
            const uint32_t now = *warp_link_set::stack_pointer_cell(ls.members[k]);
            if (now != outside[k]) {
                fail("member %zu's __stack_pointer is %#x while A is suspended, not %#x, its "
                     "value outside every activation",
                     k,
                     now,
                     outside[k]);
                break;
            }
        }
        if (!finish(a, "finish A")) {
            return __LINE__;
        }
        return ended_clean(a, "A") && g_report->failure[0] == '\0' ? 0 : __LINE__;
    });
}

/* Regression: #1129 -- an export call outside every activation resumed with
 * the state the switcher recorded at init instead of its own.
 *
 * Activation A, on native stack `a_stack`, starts and suspends. An export
 * call O outside every activation (the process's own export call, which no
 * coroutine runs) then suspends in a host call on native stack `o_stack` with
 * frames on the module's own shadow stack. A resumes and ends meanwhile, so
 * the switcher enters and leaves it while O is suspended. O resumes with the
 * __stack_pointer, the stack fences and the trap target it suspended with:
 * the frames it builds after its resumption lie below its suspended ones on
 * the module's own shadow stack, not over them, and it runs to its end with
 * every word intact. A ends intact in its own region. */
int outside_call_resumed(const char* label, int o_stack, int a_stack) {
    return isolated(label, [o_stack, a_stack] {
        LinkSet ls;
        if (load_set(ls, k_solo) != 0) {
            return __LINE__;
        }
        const uint32_t own_low = ls.plan[0].stack_low;
        const uint32_t own_high = *warp_link_set::stack_pointer_cell(ls.members[0]);
        Coroutine o;
        Coroutine a;
        setup(o, 5, o_stack, "task_then_deep", {5, 5000, 2}, 0u);
        o.outside = true;
        setup(a, 0, a_stack, "task", {0, 1000, 2}, 0u);
        if (!start(a, "start A") || !start(o, "start O outside every activation") ||
            !finish(a, "finish A while O is suspended") || !ended_clean(a, "A")) {
            return __LINE__;
        }
        if (!finish(o, "resume O, which builds frames below its suspended ones") ||
            !ended_clean(o, "O")) {
            return __LINE__;
        }
        phase("check O's frames");
        const uint32_t lo = call_u32(ls.members[0], "s_frame_lo", 5);
        const uint32_t hi = call_u32(ls.members[0], "s_frame_hi", 5);
        if (lo < own_low || hi > own_high || lo >= hi) {
            fail("O's frames [%#x, %#x) outside the module's own shadow stack [%#x, %#x)",
                 lo,
                 hi,
                 own_low,
                 own_high);
            return __LINE__;
        }
        return frames_within(k_solo, a, "A") ? 0 : __LINE__;
    });
}

/* A's native stack lies below O's, so only the shadow stack tells them
 * apart. */
int test_an_outside_call_resumed_after_an_activation_left_keeps_its_frames(void) {
    return outside_call_resumed(__func__, 2, 0);
}

/* A's native stack lies above O's: O's calls after its resumption are checked
 * against its own stack fences, not A's. */
int test_an_outside_call_resumed_below_an_activations_native_stack_runs_to_its_end(void) {
    return outside_call_resumed(__func__, 0, 2);
}

/* Regression: #1130 -- a trap of an export call outside every activation,
 * resumed after an activation left, unwound to no trap target. A starts and
 * suspends; O starts outside every activation and suspends before it traps;
 * A resumes and ends; O resumes and its trap ends O's own call. */
int test_a_trap_of_an_outside_call_resumed_after_an_activation_left_is_reported_to_its_own_call(
    void) {
    return isolated(__func__, [] {
        LinkSet ls;
        if (load_set(ls, k_solo) != 0) {
            return __LINE__;
        }
        Coroutine o;
        Coroutine a;
        setup(o, 5, 2, "boom", {5, 1}, 0u);
        o.outside = true;
        setup(a, 0, 0, "task", {0, 1000, 2}, 0u);
        if (!start(a, "start A") ||
            !start(o, "start O outside every activation, which suspends before it traps") ||
            !finish(a, "finish A while O is suspended") || !ended_clean(a, "A")) {
            return __LINE__;
        }
        if (!finish(o, "resume O, which traps")) {
            return __LINE__;
        }
        return ended_trapped(o, "O", vb::TrapCode::UNREACHABLE) ? 0 : __LINE__;
    });
}

/* The shadow-stack bytes one level of `deep` (exported by member `member`,
 * whose frame record is `prefix`) takes: how much deeper the deepest frame of
 * a 3-level call lies than that of a 2-level one, both made outside any
 * activation on the module's own shadow stack. */
uint32_t deep_level_bytes(LinkSet& ls, uint32_t member, const char* deep, const char* prefix) {
    Member& m = ls.members[member];
    m.wasm->callExportedFunctionWithName<1>(stack_fence(), deep, 6, 0, 2);
    m.wasm->callExportedFunctionWithName<1>(stack_fence(), deep, 7, 0, 3);
    const std::string frame_lo = std::string(prefix) + "_frame_lo";
    const uint32_t two = call_u32(m, frame_lo.c_str(), 6);
    const uint32_t three = call_u32(m, frame_lo.c_str(), 7);
    return two > three ? two - three : 0u;
}

/* Activation B, whose region in member `member` of `spec` lies above A's
 * there, recurses in that member's `deep` while A is suspended with frames in
 * every member, deep enough that its frames, unbounded, would run down through
 * its whole region, the gaps and regions between and kReach bytes into A's
 * region of that member. WARP's bound on the member's __stack_pointer, which
 * warp_activation_enter installs as B's stack_low there, ends B's call with
 * TrapCode::SHADOW_STACK_OVERFLOW, and A resumes with its frames intact
 * (#1131). B enters at the top of its region (#1129) or the case ends there,
 * and runs on a native stack below A's. */
int overflow(const char* label, const SetSpec& spec, uint32_t member, const char* deep,
             const char* prefix) {
    return isolated(label, [&spec, member, deep, prefix] {
        LinkSet ls;
        if (load_set(ls, spec) != 0) {
            return __LINE__;
        }
        phase("measure a level of deep");
        const uint32_t level = deep_level_bytes(ls, member, deep, prefix);
        if (level == 0u) {
            fail("a level of %s takes no shadow stack", deep);
            return __LINE__;
        }
        constexpr uint32_t kReach = 4096u;
        const uint32_t a_high = region_low(ls, 0u, member) + kRegion;
        const uint32_t b_high = region_low(ls, 1u, member) + kRegion;
        const int32_t depth = static_cast<int32_t>((b_high - a_high + kReach) / level + 1u);
        Coroutine a;
        Coroutine b;
        setup(a, 0, 2, "task", {0, 1000, 2}, 0u);
        setup(b, 1, 1, deep, {1, 2000, depth}, 1u);
        b.run.module = ls.members[member].wasm.get();
        b.require_fresh_entry = true;
        if (!start(a, "start A") || !start(b, "start B, which overflows its region")) {
            return __LINE__;
        }
        if (!ended_trapped(b, "B", vb::TrapCode::SHADOW_STACK_OVERFLOW)) {
            return __LINE__;
        }
        if (!finish(a, "finish A")) {
            return __LINE__;
        }
        return ended_clean(a, "A") && frames_within(spec, a, "A") ? 0 : __LINE__;
    });
}

int test_a_shadow_stack_overflow_traps_instead_of_corrupting_a_neighbour(void) {
    return overflow(__func__, k_solo, 0u, "deep", "s");
}

/* The same in a fixed-layout main module, whose __stack_pointer is the global
 * it defines and exports: A is suspended in its callback below libb. */
int test_a_shadow_stack_overflow_in_a_fixed_layout_main_module_traps(void) {
    return overflow(__func__, k_fixed, 0u, "deep", "m");
}

/* The same in a library: A is suspended in main's callback below libb, with
 * frames in libb, and B recurses in libb itself. */
int test_a_shadow_stack_overflow_in_a_library_traps(void) {
    return overflow(__func__, k_pair, 1u, "b_deep", "b");
}

/* The same in the library of a fixed-layout main module. */
int test_a_shadow_stack_overflow_in_the_library_of_a_fixed_layout_main_module_traps(void) {
    return overflow(__func__, k_fixed, 1u, "b_deep", "b");
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::fprintf(stderr, "usage: %s fixture-dir\n", argv[0]);
        return 2;
    }
    g_dir = argv[1];
    void* page =
        mmap(nullptr, sizeof(Report), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
    if (page == MAP_FAILED) {
        std::perror("mmap");
        return 2;
    }
    g_report = static_cast<Report*>(page);
    /* waitpid in isolated() needs every child to stay waitable: an inherited
     * SIG_IGN or SA_NOCLDWAIT would reap them on exit and fail it with
     * ECHILD. */
    struct sigaction child = {};
    child.sa_handler = SIG_DFL;
    sigemptyset(&child.sa_mask);
    if (sigaction(SIGCHLD, &child, nullptr) != 0) {
        std::perror("sigaction");
        return 2;
    }
    warp_link_set::init_environment();
    warp_link_set::set_host_imports(k_host_imports,
                                    sizeof(k_host_imports) / sizeof(k_host_imports[0]));
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_an_activation_entered_below_a_suspended_one_reaches_the_host),
        WASMOS_TEST_CASE(test_an_activation_resumed_below_a_later_one_runs_to_its_end),
        WASMOS_TEST_CASE(test_interleaved_activations_of_one_module_keep_their_frames),
        WASMOS_TEST_CASE(test_interleaved_activations_across_a_library_keep_their_frames),
        WASMOS_TEST_CASE(test_interleaved_activations_across_two_libraries_keep_their_frames),
        WASMOS_TEST_CASE(
            test_a_trap_while_another_activation_is_suspended_is_reported_to_its_own_call),
        WASMOS_TEST_CASE(
            test_a_trap_in_a_library_while_another_activation_is_suspended_in_it_is_reported_to_its_own_call),
        WASMOS_TEST_CASE(
            test_a_trap_after_the_first_activation_returned_is_reported_to_its_own_call),
        WASMOS_TEST_CASE(test_a_shadow_stack_overflow_traps_instead_of_corrupting_a_neighbour),
        WASMOS_TEST_CASE(test_a_shadow_stack_overflow_in_a_fixed_layout_main_module_traps),
        WASMOS_TEST_CASE(test_a_shadow_stack_overflow_in_a_library_traps),
        WASMOS_TEST_CASE(
            test_a_shadow_stack_overflow_in_the_library_of_a_fixed_layout_main_module_traps),
        WASMOS_TEST_CASE(
            test_interleaved_activations_of_a_fixed_layout_main_module_keep_their_frames),
        WASMOS_TEST_CASE(test_a_call_outside_every_activation_keeps_off_a_suspended_ones_region),
        WASMOS_TEST_CASE(test_a_suspended_activation_puts_back_every_members_stack_pointer),
        WASMOS_TEST_CASE(test_an_outside_call_resumed_after_an_activation_left_keeps_its_frames),
        WASMOS_TEST_CASE(
            test_an_outside_call_resumed_below_an_activations_native_stack_runs_to_its_end),
        WASMOS_TEST_CASE(
            test_a_trap_of_an_outside_call_resumed_after_an_activation_left_is_reported_to_its_own_call),
    };
    /* Every case runs, each in its own child, and every failure is named. */
    const int count = static_cast<int>(sizeof(cases) / sizeof(cases[0]));
    int order[WASMOS_TEST_MAX_CASES];
    uint64_t seed = wasmos_test_shuffle(order, count);
    int failures = 0;
    for (int i = 0; i < count; ++i) {
        const wasmos_test_case_t& test = cases[order[i]];
        wasmos_test_case_begin(test.name);
        int rc = test.fn();
        wasmos_test_case_end();
        if (rc != 0) {
            ++failures;
            std::fprintf(stderr, "FAIL %s (marker %d)\n", test.name, rc);
        } else {
            std::fprintf(stderr, "ok   %s\n", test.name);
        }
    }
    if (failures != 0) {
        std::fprintf(stderr, "test_warp_activation: %d of %d cases failed\n", failures, count);
        wasmos_test_report_seed(seed);
    }
    vb::WasmModule::destroyEnvironment();
    return failures == 0 ? 0 : 1;
}
