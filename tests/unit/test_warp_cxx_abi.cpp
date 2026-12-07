/* test_warp_cxx_abi.cpp - what the kernel's C++ throw (src/kernel/warp/cxx_abi.cpp)
 * leaves behind when an armed exception checkpoint catches it.
 *
 * The kernel has no unwinder: __cxa_throw longjmps straight to the thread's
 * checkpoint. The object __cxa_allocate_exception took from the kernel slab is
 * then the throw's to release, because nothing after the jump knows it exists.
 * A caught throw must leave the slab as it found it and must have destroyed
 * the object, however often it happens.
 *
 * Regression: #416 -- a ring-3 host call now recovers from WARP's refusal of a
 * guest range at a checkpoint (warp_linmem_probe), so a guest can throw on
 * demand by passing bad pointers; each throw left its exception object in the
 * shared kernel slab, which repeated bad calls could exhaust.
 *
 * cxx_abi.cpp is compiled as is; the slab, the log and the checkpoint lookup
 * are this file's, so the slab can count. */

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>

extern "C" {
#include "klog.h"
#include "kpanic.h"
#include "slab.h"
#include "warp_exception.h"
}

#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);                     \
            std::abort();                                                                          \
        }                                                                                          \
    } while (0)

/* ---- the kernel pieces cxx_abi.cpp links against ------------------------- */

static long g_live_blocks;
static long g_allocs;

extern "C" void* kalloc_small(size_t size) {
    ++g_allocs;
    ++g_live_blocks;
    return std::malloc(size);
}
extern "C" void kfree_small(void* ptr) {
    if (ptr) {
        --g_live_blocks;
        std::free(ptr);
    }
}
extern "C" void klog_write(const char*) {}
/* A throw with no armed checkpoint panics; no case here should reach it. */
extern "C" __attribute__((noreturn)) void kpanic(const char* reason, uint64_t, uint64_t) {
    std::fprintf(stderr, "FAIL kpanic: %s\n", reason ? reason : "(null)");
    std::abort();
}
extern "C" void klog_printf(const char*, ...) {}

static warp_exception_checkpoint_t g_ckpt;
extern "C" warp_exception_checkpoint_t* warp_exception_get_checkpoint(void) {
    return &g_ckpt;
}
extern "C" void warp_exception_abandon(warp_exception_checkpoint_t* ckpt) {
    ckpt->guard_count = 0;
    ckpt->sjlj_top = nullptr;
    ckpt->active = 0;
}
extern "C" void warp_exception_note_guard(unsigned long long*) {}
extern "C" void warp_exception_drop_guard(unsigned long long*) {}

/* ---- a thrown type that counts its destructions --------------------------- */

static int g_destroyed;

struct Probe : std::exception {
    ~Probe() override {
        ++g_destroyed;
    }
    const char* what() const noexcept override {
        return "probe";
    }
};

[[noreturn]] __attribute__((noinline)) static void throw_probe() {
    throw Probe();
}

/* Throw once under an armed checkpoint. Returns whether the checkpoint caught
 * it. */
static bool throw_and_catch() {
    volatile bool caught = false;
    g_ckpt.active = 1;
    if (warp_setjmp(g_ckpt.jbuf) == 0) {
        throw_probe();
    } else {
        caught = true;
    }
    g_ckpt.active = 0;
    return caught;
}

static void test_a_caught_throw_releases_its_object() {
    g_live_blocks = 0;
    g_allocs = 0;
    g_destroyed = 0;
    CHECK(throw_and_catch(), "the armed checkpoint catches the throw");
    CHECK(g_allocs == 1, "the throw allocated its object from the slab");
    CHECK(g_destroyed == 1, "the caught object was destroyed");
    CHECK(g_live_blocks == 0, "and its block returned to the slab");
}

static void test_repeated_throws_leave_the_slab_as_they_found_it() {
    g_live_blocks = 0;
    g_allocs = 0;
    g_destroyed = 0;
    for (int i = 0; i < 10000; ++i) {
        CHECK(throw_and_catch(), "every throw is caught");
    }
    CHECK(g_allocs == 10000, "each throw allocated an object");
    CHECK(g_destroyed == 10000, "each object was destroyed");
    CHECK(g_live_blocks == 0, "none of them is left in the slab");
}

int main() {
    test_a_caught_throw_releases_its_object();
    test_repeated_throws_leave_the_slab_as_they_found_it();
    std::printf("test_warp_cxx_abi: ok\n");
    return 0;
}
