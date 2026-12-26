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
 * cxx_abi.cpp is compiled as is, with the real WARP log line (log_line.c); the
 * slab, the log writes, the checkpoint and the thread's log line are this
 * file's, so the slab can count and the log can be read back. */

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <string>
#include <vector>

extern "C" {
#include "klog.h"
#include "kpanic.h"
#include "slab.h"
#include "warp_exception.h"
#include "warp_log.h"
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
/* Every kernel-log write, in order. */
static std::vector<std::string> g_writes;
extern "C" void klog_write(const char* s) {
    g_writes.emplace_back(s);
}
/* A throw with no armed checkpoint panics; no case here should reach it. */
extern "C" __attribute__((noreturn)) void kpanic(const char* reason, uint64_t, uint64_t) {
    std::fprintf(stderr, "FAIL kpanic: %s\n", reason ? reason : "(null)");
    std::abort();
}
extern "C" void klog_printf(const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    g_writes.emplace_back(buf);
}

static warp_log_line_t g_line;
extern "C" warp_log_line_t* warp_log_line_current(void) {
    return &g_line;
}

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

/* A throw longjmps past the rest of a log statement the thread was collecting:
 * what it collected is written, ended, before the throw is reported, so the log
 * reads in the order things happened and the next statement does not open with
 * it. Review of PR #1086: it was written after the throw line. */
static void test_a_throw_writes_the_statement_it_cut_short_first() {
    g_writes.clear();
    std::memset(&g_line, 0, sizeof(g_line));
    const char partial[] = "Linking failed for: ";
    warp_log_line_append(&g_line, partial, sizeof(partial) - 1u);
    CHECK(throw_and_catch(), "the armed checkpoint catches the throw");
    CHECK(g_writes.size() == 2u, "the cut-short statement and the throw are two writes");
    CHECK(g_writes[0] == "[warp] Linking failed for: \n",
          "the cut-short statement is written first, whole and ended");
    CHECK(g_writes[1].rfind("[warp] throw ", 0) == 0, "then the throw is reported");
    CHECK(g_line.len == 0 && g_line.continued == 0, "the line is empty for the next statement");
}

int main() {
    test_a_throw_writes_the_statement_it_cut_short_first();
    test_a_caught_throw_releases_its_object();
    test_repeated_throws_leave_the_slab_as_they_found_it();
    std::printf("test_warp_cxx_abi: ok\n");
    return 0;
}
