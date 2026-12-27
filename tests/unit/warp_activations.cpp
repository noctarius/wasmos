/* warp_activations.cpp - the activation scheduler of warp_activations.hpp. */
#include "warp_activations.hpp"

#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <mutex>

#include <pthread.h>
#include <sys/mman.h>

#include "src/core/runtime/TrapException.hpp"

namespace warp_activations {

/* An activation's thread. Allocated by start and freed once the thread is
 * joined; the Runner of a thread that never ends stays allocated, so that
 * thread's wait always refers to live state. */
struct Runner {
    uint64_t token = 0;               /* the baton value that runs it; never reused */
    Activation* activation = nullptr; /* nullptr once its case was reset */
    int stack_index = 0;              /* the native stack it holds until joined */
    pthread_t thread = {};            /* valid once start's pthread_create returned */
    std::condition_variable wake;     /* it waits here while suspended */
    bool exited = false;              /* its thread is returning from thread_main */
    Activation* ended_here = nullptr; /* the activation whose call ended on this thread */
};

namespace {

/* The baton value of the driver; activations' tokens start at 1. */
constexpr uint64_t kDriver = 0;

std::mutex g_mu;
std::condition_variable g_driver_wake;
uint64_t g_running = kDriver;
uint64_t g_next_token = 1;

vb::WasmModule* g_module = nullptr;
Hooks g_hooks;
std::vector<Activation*> g_started;
uint8_t* g_stacks = nullptr;
Runner* g_stack_holder[kStacks] = {};
std::string g_failure;

/* The Runner of the calling activation thread: thread-local, so it names the
 * OS thread even while that thread runs on another activation's native
 * stack. Read through self(), never directly: a function may keep the
 * address of a thread-local in its frame, and a frame that another thread
 * continues after a trap unwound onto its stack then names the wrong one. */
thread_local Runner* t_self = nullptr;

__attribute__((noinline)) Runner* self() {
    return t_self;
}

/* The lowest native stack address an activation's JIT code may reach, the
 * stack top its export call passes (WasmModule::setStackTop): kHostReserve
 * above the low end of its native stack, which leaves the rest of the stack
 * to its frames and kHostReserve below the fence to the host code its import
 * calls run. */
constexpr size_t kHostReserve = 64u * 1024u;

uint8_t* fence_of(const Activation& a) {
    return stack(a.stack_index) + kHostReserve;
}

bool fail(const char* format, ...) __attribute__((format(printf, 1, 2)));

/* Records why a switch failed; returns false. */
bool fail(const char* format, ...) {
    char text[256];
    va_list ap;
    va_start(ap, format);
    std::vsnprintf(text, sizeof text, format, ap);
    va_end(ap);
    g_failure = text;
    return false;
}

/* Joins every thread of the case that ended and frees its native stack.
 * Called with g_mu held; a thread marks itself exited under g_mu right before
 * it returns, so the join does not wait for anything else. */
void join_exited(std::unique_lock<std::mutex>& lock) {
    for (Activation* a : g_started) {
        Runner* r = a->runner;
        if (r == nullptr || !r->exited || g_stack_holder[r->stack_index] != r) {
            continue;
        }
        g_stack_holder[r->stack_index] = nullptr;
        lock.unlock();
        pthread_join(r->thread, nullptr);
        lock.lock();
    }
}

/* Whether every started activation's call that ended ended on its own
 * thread; sets the failure naming the first that did not. */
bool calls_ended_at_home() {
    for (Activation* a : g_started) {
        for (Activation* b : g_started) {
            if (b != a && b->runner->ended_here == a) {
                return fail("activation %d's call ended on activation %d's thread: a trap in "
                            "activation %d unwound onto activation %d's native stack",
                            static_cast<int>(a->id),
                            static_cast<int>(b->id),
                            static_cast<int>(b->id),
                            static_cast<int>(a->id));
            }
        }
    }
    return true;
}

/* Hands the baton to suspended `a` and waits until a thread hands it back. */
bool switch_to(Activation& a) {
    std::unique_lock<std::mutex> lock(g_mu);
    g_running = a.runner->token;
    a.runner->wake.notify_one();
    g_driver_wake.wait(lock, [] { return g_running == kDriver; });
    join_exited(lock);
    return calls_ended_at_home();
}

/* Whether `a` holds the baton's wait: started, not ended, its thread alive. */
bool suspended(const Activation& a) {
    std::lock_guard<std::mutex> lock(g_mu);
    if (a.runner == nullptr) {
        return fail("activation %d was never started", a.id);
    }
    if (a.done) {
        return fail("activation %d has already ended", a.id);
    }
    if (a.runner->exited || a.runner->ended_here != nullptr) {
        return fail("activation %d's thread ended without its call ending", a.id);
    }
    return true;
}

void call(Activation& a) {
    vb::WasmModule* module = a.module != nullptr ? a.module : g_module;
    const int32_t* v = a.args.data();
    if (a.args.size() == 1u) {
        a.result = module->callExportedFunctionWithName<1>(a.fence, a.entry, v[0])[0].i32;
    } else if (a.args.size() == 2u) {
        a.result = module->callExportedFunctionWithName<1>(a.fence, a.entry, v[0], v[1])[0].i32;
    } else {
        a.result =
            module->callExportedFunctionWithName<1>(a.fence, a.entry, v[0], v[1], v[2])[0].i32;
    }
}

void* thread_main(void* arg) {
    Runner* r = static_cast<Runner*>(arg);
    t_self = r;
    std::unique_lock<std::mutex> lock(g_mu);
    const uint64_t token = r->token;
    r->wake.wait(lock, [token] { return g_running == token; });
    Activation& a = *r->activation;
    lock.unlock();
    a.fence = fence_of(a);
    if (g_hooks.before_call) {
        g_hooks.before_call(a);
    }
    try {
        call(a);
    } catch (const vb::TrapException& trap) {
        a.trapped = true;
        a.trap_code = static_cast<uint32_t>(trap.getTrapCode());
        a.error = trap.what();
    } catch (const std::exception& e) {
        a.error = e.what();
    }
    if (g_hooks.after_call) {
        g_hooks.after_call(a);
    }
    lock.lock();
    /* `r` lies in this frame on a's native stack; self() is the thread's own
     * Runner, which differs when a trap of another activation unwound into
     * a's frames on this thread. Such a thread does not return: that would
     * end a's thread in its stead from a's frames. It stays blocked here for
     * the rest of the process, its own native stack held. */
    Runner* thread = self();
    a.done = true;
    thread->ended_here = &a;
    thread->exited = thread == r;
    g_running = kDriver;
    g_driver_wake.notify_one();
    while (thread != r) {
        thread->wake.wait(lock);
    }
    return nullptr;
}

} // namespace

uint8_t* stack(int i) {
    if (g_stacks == nullptr) {
        void* p = mmap(
            nullptr, kStackBytes * kStacks, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (p == MAP_FAILED) {
            return nullptr;
        }
        g_stacks = static_cast<uint8_t*>(p);
    }
    return g_stacks + static_cast<size_t>(i) * kStackBytes;
}

void configure(vb::WasmModule* module, const Hooks& hooks) {
    g_module = module;
    g_hooks = hooks;
}

bool start(Activation& a) {
    if (a.runner != nullptr) {
        return fail("activation %d was started before", a.id);
    }
    if (a.stack_index < 0 || a.stack_index >= kStacks) {
        return fail(
            "activation %d names native stack %d, which does not exist", a.id, a.stack_index);
    }
    if (g_stack_holder[a.stack_index] != nullptr) {
        return fail("native stack %d is still held by a thread of an activation that never ended",
                    a.stack_index);
    }
    uint8_t* s = stack(a.stack_index);
    pthread_attr_t attr;
    if (s == nullptr || pthread_attr_init(&attr) != 0) {
        return fail("activation %d: native stack %d cannot be set up", a.id, a.stack_index);
    }
    Runner* r = new Runner();
    r->token = g_next_token++;
    r->activation = &a;
    r->stack_index = a.stack_index;
    bool ok = pthread_attr_setstack(&attr, s, kStackBytes) == 0 &&
              pthread_create(&r->thread, &attr, thread_main, r) == 0;
    pthread_attr_destroy(&attr);
    if (!ok) {
        delete r;
        return fail("activation %d: no thread", a.id);
    }
    a.runner = r;
    g_stack_holder[a.stack_index] = r;
    g_started.push_back(&a);
    return switch_to(a);
}

bool resume(Activation& a) {
    return suspended(a) && switch_to(a);
}

bool finish(Activation& a) {
    if (!suspended(a) || !switch_to(a)) {
        return false;
    }
    if (!a.done) {
        return fail("activation %d suspended again instead of ending; its thread stays "
                    "blocked on native stack %d",
                    a.id,
                    a.stack_index);
    }
    return true;
}

const char* failure() {
    return g_failure.c_str();
}

Activation* find(int32_t id) {
    for (Activation* a : g_started) {
        if (a->id == id) {
            return a;
        }
    }
    return nullptr;
}

void yield_to_driver(int32_t id) {
    Runner* r = self();
    if (r == nullptr || r->activation == nullptr || r->activation->id != id) {
        std::fprintf(stderr,
                     "warp_activations: activation %d yielded on a thread not its own\n",
                     static_cast<int>(id));
        std::abort();
    }
    std::unique_lock<std::mutex> lock(g_mu);
    g_running = kDriver;
    g_driver_wake.notify_one();
    const uint64_t token = r->token;
    r->wake.wait(lock, [token] { return g_running == token; });
}

int reset() {
    std::unique_lock<std::mutex> lock(g_mu);
    join_exited(lock);
    int stale = 0;
    for (Activation* a : g_started) {
        Runner* r = a->runner;
        a->runner = nullptr;
        if (g_stack_holder[r->stack_index] == r) {
            r->activation = nullptr;
            ++stale;
        } else {
            delete r;
        }
    }
    g_started.clear();
    g_hooks = Hooks();
    g_module = nullptr;
    return stale;
}

} // namespace warp_activations
