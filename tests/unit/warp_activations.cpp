/* warp_activations.cpp - the activation scheduler of warp_activations.hpp. */
#include "warp_activations.hpp"

#include <condition_variable>
#include <exception>
#include <mutex>

#include <sys/mman.h>

#include "src/core/runtime/TrapException.hpp"

namespace warp_activations {

namespace {

constexpr int32_t kDriver = -1;

std::mutex g_mu;
std::condition_variable g_cv;
int32_t g_running = kDriver;

vb::WasmModule* g_module = nullptr;
Hooks g_hooks;
std::vector<Activation*> g_started;
uint8_t* g_stacks = nullptr;

/* The lowest native stack address the JIT code may reach, 256 KiB below the
 * caller's frame: the stack top every export call of an activation passes
 * (WasmModule::setStackTop). */
uint8_t* fence_here() {
    uint8_t marker = 0;
    return reinterpret_cast<uint8_t*>(reinterpret_cast<uintptr_t>(&marker) -
                                      static_cast<uintptr_t>(256u * 1024u));
}

/* Runs the driver until activation `id` hands the baton back. */
void run_until_switch(int32_t id) {
    std::unique_lock<std::mutex> lock(g_mu);
    g_running = id;
    g_cv.notify_all();
    g_cv.wait(lock, [] { return g_running == kDriver; });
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
    Activation& a = *static_cast<Activation*>(arg);
    std::unique_lock<std::mutex> lock(g_mu);
    g_cv.wait(lock, [&a] { return g_running == a.id; });
    lock.unlock();
    a.fence = fence_here();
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
    a.done = true;
    g_running = kDriver;
    g_cv.notify_all();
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
    uint8_t* s = stack(a.stack_index);
    pthread_attr_t attr;
    if (s == nullptr || pthread_attr_init(&attr) != 0) {
        return false;
    }
    bool ok = pthread_attr_setstack(&attr, s, kStackBytes) == 0 &&
              pthread_create(&a.thread, &attr, thread_main, &a) == 0;
    pthread_attr_destroy(&attr);
    if (!ok) {
        return false;
    }
    a.started = true;
    g_started.push_back(&a);
    run_until_switch(a.id);
    return true;
}

void resume(Activation& a) {
    run_until_switch(a.id);
}

void finish(Activation& a) {
    run_until_switch(a.id);
    pthread_join(a.thread, nullptr);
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
    std::unique_lock<std::mutex> lock(g_mu);
    g_running = kDriver;
    g_cv.notify_all();
    g_cv.wait(lock, [id] { return g_running == id; });
}

void reset() {
    g_started.clear();
    g_hooks = Hooks();
    g_module = nullptr;
}

} // namespace warp_activations
