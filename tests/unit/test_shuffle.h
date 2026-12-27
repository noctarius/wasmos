#ifndef WASMOS_TEST_SHUFFLE_H
#define WASMOS_TEST_SHUFFLE_H

/* test_shuffle.h - run a suite's cases in a randomized order.
 *
 * Why. A suite written as `if (rc == 0) rc = test_a(); if (rc == 0) rc =
 * test_b();` only ever proves the cases pass IN THAT ORDER. A case that leaks
 * state -- a static left set, a global runtime pointer, a table not reset --
 * makes its neighbour pass for the wrong reason, and the suite stays green
 * until someone reorders it or a harness runs the cases differently. That is
 * not hypothetical here: the Rust coroutine suite failed roughly 1 run in 10
 * because libtest ran its cases on parallel threads and they raced on
 * coroutines_wasm.c's g_current_runtime. Order-independence is a property worth
 * testing, so this shuffles.
 *
 * Reproducibility is the whole trick. A randomized order that cannot be
 * replayed turns a real bug into a ghost, so the seed is printed BEFORE the
 * first case runs and flushed immediately -- not on failure. A suite that
 * aborts, segfaults or hangs never reaches its failure path, and those are
 * precisely the runs whose order you need back. Setting WASMOS_TEST_SEED
 * replays it.
 *
 * The generator is a fixed splitmix64 rather than the host's. srand()/rand() are
 * seed-deterministic too, but only per libc implementation: the sequence for a
 * given seed differs between Apple libc, glibc and musl, so a seed printed by a
 * CI failure on Linux would replay a DIFFERENT order on a developer's macOS box
 * -- which is the one job the seed has. (arc4random cannot be seeded at all.)
 * Five lines buys a seed that means the same thing everywhere.
 *
 * Three entry points, because the suites here come in three shapes.
 *
 * A suite whose cases return a marker, and which stops at the first failure:
 *     static const wasmos_test_case_t k_cases[] = {
 *         WASMOS_TEST_CASE(test_a),
 *         WASMOS_TEST_CASE(test_b),
 *     };
 *     int main(void) { return wasmos_test_run_all(k_cases, 2); }
 *
 * A suite whose cases return nothing and report through their own failure
 * counter, so every case runs:
 *     static const wasmos_test_void_case_t k_cases[] = { ... };
 *     uint64_t seed = wasmos_test_run_all_void(k_cases, 2);
 *     if (failures) wasmos_test_report_seed(seed);
 *
 * A suite that already has its own named table and failure counter keeps its
 * runner and shuffles the order it walks, bracketing each case with the
 * watchdog calls the two runners make on its behalf:
 *     int order[WASMOS_TEST_MAX_CASES];
 *     uint64_t seed = wasmos_test_shuffle(order, count);
 *     for (int i = 0; i < count; ++i) {
 *         wasmos_test_case_begin(tests[order[i]].name);
 *         run(tests[order[i]]);
 *         wasmos_test_case_end();
 *     }
 *     if (failures) wasmos_test_report_seed(seed);
 *
 * Every case runs under a watchdog (wasmos_test_case_begin). A case still
 * running after WASMOS_TEST_CASE_TIMEOUT seconds ends the process with its name
 * and the seed, so a corrupted list walked forever or a lost wake fails the
 * gate readably instead of stalling it.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

/* Some of these suites compile with src/libc/include on the include path, where
 * wasmos's own freestanding headers shadow the host's and declare far less.
 * They still LINK against the host libc, so the functions used here are
 * declared directly, with signatures identical to the host's (and to wasmos's,
 * for the four it also declares).
 * Declaring them unconditionally rather than behind a shadow-detecting guard is
 * deliberate: a guard would depend on whether this header is included before or
 * after the ones it is detecting. The extern "C" is load-bearing for the C++
 * suites: without it these would be declared with C++ linkage and fail to
 * resolve against libc.
 *
 * Include this header AFTER the system headers. A host header may attach an
 * asm label to a function (Darwin's write, glibc's signal under -std=c11), and
 * a label cannot be applied after a plain declaration has been seen; a plain
 * redeclaration after the labelled one is accepted and inherits the label. */
#ifdef __cplusplus
extern "C" {
#endif
extern char* getenv(const char* name);
extern unsigned long long strtoull(const char* text, char** end, int base);
extern long write(int fd, const void* buf, unsigned long count);
extern void _exit(int status) __attribute__((noreturn));
/* Not every shadowing <stdio.h> declares fflush (the kernel's declares only the
 * printf family); each of them, and the host's, does define FILE. */
extern int fflush(FILE* stream);
/* glibc declares alarm and signal __THROW, which is noexcept(true) in C++, and
 * C++ requires every declaration of a function to agree on it. Neither Darwin
 * nor wasmos's headers declare them noexcept. */
#if defined(__cplusplus) && defined(__GLIBC__)
#define WASMOS_TEST_LIBC_NOEXCEPT noexcept(true)
#else
#define WASMOS_TEST_LIBC_NOEXCEPT
#endif
extern unsigned int alarm(unsigned int seconds) WASMOS_TEST_LIBC_NOEXCEPT;
extern void (*signal(int sig, void (*handler)(int)) WASMOS_TEST_LIBC_NOEXCEPT)(int);
#ifdef __cplusplus
}
#endif

/* How the watchdog reaches a case that outlived its bound.
 *
 * Normally SIGALRM: it needs nothing beyond the declarations above, so it works
 * in every suite, threaded or not, shadow headers or not. ThreadSanitizer
 * defers an asynchronous signal until the receiving thread calls an intercepted
 * function, and a case spinning on an atomic (a lock never released, a list
 * walked in a cycle) never does, so on Linux the handler would never run. A
 * TSan build therefore watches from a thread of its own instead. TSan builds
 * are threaded and compile against the host's headers, so <pthread.h> and
 * <time.h> are available to them. */
#if defined(__SANITIZE_THREAD__)
#define WASMOS_TEST_WATCHDOG_THREAD 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define WASMOS_TEST_WATCHDOG_THREAD 1
#endif
#endif
#ifdef WASMOS_TEST_WATCHDOG_THREAD
#include <pthread.h>
#include <time.h>
#endif

/* SIGALRM's number. POSIX leaves it to the implementation, and <signal.h> is
 * not includable beside wasmos's shadow headers; every host this suite runs on
 * (Linux on x86_64 and arm64, Darwin) uses 14. */
#define WASMOS_TEST_SIGALRM 14

/* A case's bound when WASMOS_TEST_CASE_TIMEOUT is unset or empty, in seconds.
 * The slowest case measured is test_warp_compat_sync's spinlock contention, up
 * to about 60 s on a loaded host; every other case finishes in seconds. */
#define WASMOS_TEST_CASE_TIMEOUT_DEFAULT_S 120u

/* Exit status of a process the watchdog ended: coreutils timeout(1)'s, so a
 * runner treats it the way it treats any other timed-out command. */
#define WASMOS_TEST_TIMEOUT_EXIT_STATUS 124

/* Upper bound on a suite's case count, set by the fixed-size order[] array the
 * two runners put on the stack. A larger count is rejected rather than
 * truncated, so a suite that outgrows this fails loudly. Raising it costs
 * 4 bytes of stack per case. */
#define WASMOS_TEST_MAX_CASES 256

/* A case returns 0 to pass. Any non-zero value is a failure marker naming the
 * assertion that failed -- by convention __LINE__, which the runner prints. */
typedef int (*wasmos_test_fn_t)(void);

typedef struct {
    const char* name; /* Borrowed; must outlive the run. WASMOS_TEST_CASE supplies a literal. */
    wasmos_test_fn_t fn;
} wasmos_test_case_t;

/* The other case shape in this tree: a void case that reports through the
 * suite's own failure counter rather than by returning a marker. */
typedef void (*wasmos_test_void_fn_t)(void);

typedef struct {
    const char* name; /* Borrowed; must outlive the run. */
    wasmos_test_void_fn_t fn;
} wasmos_test_void_case_t;

/* Table entry for a case, naming it with its own identifier so the name printed
 * on failure cannot drift from the function actually run. Takes a function
 * designator, not a pointer expression: the argument is stringified. */
#define WASMOS_TEST_CASE(function) {#function, function}

/* One splitmix64 draw, advancing *state in place.
 *
 * The state chains through the raw counter -- *state accumulates the golden
 * constant and the mixing is applied only to the returned value. tests/unit/as/
 * shuffle.ts chains through the mixed output instead, so the same seed yields a
 * different sequence there: a seed reproduces an order within one of the two
 * helpers, never across both. */
static inline uint64_t wasmos_test_next_random(uint64_t* state) {
    uint64_t z = (*state += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

/* Write `prefix` followed by `seed` as 16 lowercase hex digits and a newline
 * straight to fd 1.
 *
 * Unbuffered, and free of any stream object: wasmos's <stdio.h> has its own
 * FILE type that is not the host's, so no FILE* may be passed across. The line
 * is assembled in a 96-byte stack buffer, and the prefix is truncated to leave
 * room for the 16 digits and the newline -- a long prefix loses its tail, the
 * seed is never lost. A write failure is ignored; there is nowhere to report it
 * that would be more reliable than the write itself. */
static inline void wasmos_test_write_seed(const char* prefix, uint64_t seed) {
    char line[96];
    unsigned pos = 0;
    while (prefix[pos] && pos + 20u < sizeof(line)) {
        line[pos] = prefix[pos];
        ++pos;
    }
    for (int shift = 60; shift >= 0; shift -= 4) {
        line[pos++] = "0123456789abcdef"[(seed >> shift) & 0xFu];
    }
    line[pos++] = '\n';
    (void)write(1, line, pos);
}

/* The seed for this run: WASMOS_TEST_SEED when set to a non-empty value,
 * otherwise one derived from the stack address of a local.
 *
 * WASMOS_TEST_SEED is parsed with base 0, so 0x-prefixed hex -- the form
 * wasmos_test_write_seed prints -- and plain decimal both work. An unparsable
 * value yields 0, which is a perfectly usable seed rather than an error, so a
 * typo silently replays the "seed 0" order instead of failing. Setting it to the
 * empty string is the same as not setting it. */
static inline uint64_t wasmos_test_seed(void) {
    const char* configured = getenv("WASMOS_TEST_SEED");
    if (configured && configured[0]) {
        return strtoull(configured, 0, 0);
    }
    /* Address-space layout is the one source of per-run entropy available
     * without pulling in time or process headers, and it varies under ASLR. */
    uintptr_t entropy = (uintptr_t)(void*)&configured;
    return (uint64_t)entropy * 0x2545F4914F6CDD1Dull;
}

/* The watchdog's state, one per translation unit: the runner that brackets a
 * case and the code that reports it live in the same one. `current` is the
 * running case's name (borrowed from the case table, NULL between cases).
 * Every field the reporting side reads is accessed atomically: it runs in a
 * signal handler, or on the watchdog thread of a TSan build. */
typedef struct {
    const char* current;
    uint64_t seed;          /* this run's order, set by wasmos_test_shuffle */
    int seeded;             /* 1 once `seed` is set */
    unsigned int timeout_s; /* the running case's bound; 0 = none */
    int started;            /* 1 once SIGALRM is routed here, or the thread runs */
#ifdef WASMOS_TEST_WATCHDOG_THREAD
    unsigned long generation; /* bumped by every begin and end */
#endif
} wasmos_test_watchdog_t;

static inline wasmos_test_watchdog_t* wasmos_test_watchdog(void) {
    static wasmos_test_watchdog_t watchdog;
    return &watchdog;
}

/* The running case outlived its bound: report it on fd 1 and end the process
 * with WASMOS_TEST_TIMEOUT_EXIT_STATUS. Runs as the SIGALRM handler, or on the
 * watchdog thread of a TSan build (`sig` is then 0).
 *
 * Only write() and _exit() are called, both async-signal-safe; the line is
 * assembled on the stack. SIGALRM is process-directed, so in a suite whose main
 * thread is blocked joining a stuck worker any thread may run this, which is
 * why it reads shared state rather than anything thread-local. */
static inline void wasmos_test_watchdog_fire(int sig) {
    wasmos_test_watchdog_t* watchdog = wasmos_test_watchdog();
    const char* name = __atomic_load_n(&watchdog->current, __ATOMIC_ACQUIRE);
    char line[192];
    unsigned pos = 0;
    char digits[10];
    int ndigits = 0;
    unsigned int seconds = __atomic_load_n(&watchdog->timeout_s, __ATOMIC_RELAXED);

    (void)sig;
    if (!name) {
        name = "(between cases)";
    }
    for (const char* p = "TIMEOUT "; *p; ++p) {
        line[pos++] = *p;
    }
    while (*name && pos + 64u < sizeof(line)) {
        line[pos++] = *name++;
    }
    for (const char* p = ": still running after "; *p; ++p) {
        line[pos++] = *p;
    }
    do {
        digits[ndigits++] = (char)('0' + seconds % 10u);
        seconds /= 10u;
    } while (seconds && ndigits < (int)sizeof(digits));
    while (ndigits) {
        line[pos++] = digits[--ndigits];
    }
    for (const char* p = " s (WASMOS_TEST_CASE_TIMEOUT)\n"; *p; ++p) {
        line[pos++] = *p;
    }
    /* write() and _exit() are async-signal-safe (POSIX.1-2017 2.4.3); the check
     * cannot see it because they are declared above, not by <unistd.h>. */
    (void)write(1, line, pos); // NOLINT(bugprone-signal-handler)
    if (__atomic_load_n(&watchdog->seeded, __ATOMIC_ACQUIRE)) {
        wasmos_test_write_seed("  replay this order with WASMOS_TEST_SEED=0x", watchdog->seed);
    }
    _exit(WASMOS_TEST_TIMEOUT_EXIT_STATUS); // NOLINT(bugprone-signal-handler)
}

#ifdef WASMOS_TEST_WATCHDOG_THREAD
/* The TSan build's watchdog: wakes every 100 ms and fires once the same case
 * has been running, unbracketed by another begin or end, for its bound. Time is
 * counted in sleeps, so a loaded host stretches the bound and never shortens
 * it. Detached; it ends with the process. */
static inline void* wasmos_test_watchdog_thread(void* arg) {
    wasmos_test_watchdog_t* watchdog = (wasmos_test_watchdog_t*)arg;
    unsigned long seen = 0;
    unsigned long elapsed_ms = 0;
    for (;;) {
        struct timespec tick = {0, 100L * 1000L * 1000L};
        nanosleep(&tick, 0);
        unsigned long generation = __atomic_load_n(&watchdog->generation, __ATOMIC_ACQUIRE);
        unsigned int timeout_s = __atomic_load_n(&watchdog->timeout_s, __ATOMIC_RELAXED);
        if (generation != seen || !timeout_s ||
            !__atomic_load_n(&watchdog->current, __ATOMIC_ACQUIRE)) {
            seen = generation;
            elapsed_ms = 0;
            continue;
        }
        elapsed_ms += 100u;
        if (elapsed_ms >= (unsigned long)timeout_s * 1000u) {
            wasmos_test_watchdog_fire(0);
        }
    }
    return 0;
}
#endif

/**
 * Mark `name` as the running case and arm its bound. Pair with
 * wasmos_test_case_end once the case returns.
 *
 * The bound is WASMOS_TEST_CASE_TIMEOUT whole seconds (base 0, like
 * WASMOS_TEST_SEED), read on every call so a child process that sets it gets
 * its own; unset or empty means WASMOS_TEST_CASE_TIMEOUT_DEFAULT_S, and 0
 * disables the watchdog, for a case stopped in a debugger. It bounds each case
 * on its own: every call re-arms it, so a suite of many slow cases is never
 * stopped for its total.
 *
 * `name` is borrowed and must outlive the case; a case table's literal does.
 * Output a case prints itself after this call is lost if the watchdog fires
 * before it is flushed.
 * Outside TSan builds the watchdog owns SIGALRM for the life of the process, so
 * a case must not use alarm() or SIGALRM itself. In a TSan build a child forked
 * without exec has no watchdog thread (and TSan refuses to start threads in
 * one); a suite that needs its children bounded execs them.
 */
static inline void wasmos_test_case_begin(const char* name) {
    wasmos_test_watchdog_t* watchdog = wasmos_test_watchdog();
    /* The watchdog ends the process with _exit, which discards stdio buffers,
     * and stdout is fully buffered on CI's pipe: flushed here, everything the
     * earlier cases printed (a [fail] line, a progress marker) survives a hang.
     * fflush(0) rather than fflush(stdout): wasmos's <stdio.h> spells stdout
     * as a function the host libc does not have. */
    (void)fflush(0);
    const char* configured = getenv("WASMOS_TEST_CASE_TIMEOUT");
    unsigned int timeout_s = WASMOS_TEST_CASE_TIMEOUT_DEFAULT_S;
    if (configured && configured[0]) {
        timeout_s = (unsigned int)strtoull(configured, 0, 0);
    }
    __atomic_store_n(&watchdog->timeout_s, timeout_s, __ATOMIC_RELAXED);
    __atomic_store_n(&watchdog->current, name, __ATOMIC_RELEASE);
#ifdef WASMOS_TEST_WATCHDOG_THREAD
    __atomic_add_fetch(&watchdog->generation, 1u, __ATOMIC_RELEASE);
    if (timeout_s && !watchdog->started) {
        pthread_t thread;
        if (pthread_create(&thread, 0, wasmos_test_watchdog_thread, watchdog) == 0) {
            pthread_detach(thread);
            watchdog->started = 1;
        }
    }
#else
    if (timeout_s && !watchdog->started) {
        (void)signal(WASMOS_TEST_SIGALRM, wasmos_test_watchdog_fire);
        watchdog->started = 1;
    }
    if (timeout_s) {
        (void)alarm(timeout_s);
    }
#endif
}

/** Disarm the bound wasmos_test_case_begin armed; the case returned. */
static inline void wasmos_test_case_end(void) {
    wasmos_test_watchdog_t* watchdog = wasmos_test_watchdog();
#ifdef WASMOS_TEST_WATCHDOG_THREAD
    __atomic_add_fetch(&watchdog->generation, 1u, __ATOMIC_RELEASE);
#else
    if (__atomic_load_n(&watchdog->timeout_s, __ATOMIC_RELAXED)) {
        (void)alarm(0);
    }
#endif
    __atomic_store_n(&watchdog->current, (const char*)0, __ATOMIC_RELEASE);
}

/**
 * Fill `order[0..count)` with a seed-determined permutation of 0..count-1 and
 * return the seed, which the caller reports if anything fails.
 *
 * `order` must have room for `count` ints; the caller owns it and it is written
 * in full. A NULL `order` or a non-positive `count` leaves it untouched and
 * returns the seed without printing it -- the seed line marks a shuffle that
 * actually happened.
 *
 * A `count` past WASMOS_TEST_MAX_CASES aborts the process. Direct callers size
 * `order` with that macro (the third pattern above), so writing past it is a
 * stack overflow whose symptom is a segfault in an unrelated later case; and
 * declining to fill `order` instead would leave that caller iterating
 * uninitialised indices, which is worse. Growing a suite past the cap is a
 * one-line change to the macro -- but it has to be noticed first.
 */
static inline uint64_t wasmos_test_shuffle(int* order, int count) {
    uint64_t seed = wasmos_test_seed();
    uint64_t state = seed;

    if (!order || count <= 0) {
        return seed;
    }
    if (count > WASMOS_TEST_MAX_CASES) {
        /* Raw write and _exit for the same reason wasmos_test_write_seed uses
         * them: suites compiling against wasmos's own headers have neither the
         * host's stdout nor its exit. */
        wasmos_test_write_seed(
            "test_shuffle: case count exceeds WASMOS_TEST_MAX_CASES; raise it: 0x",
            (uint64_t)count);
        _exit(1);
    }
    for (int i = 0; i < count; ++i) {
        order[i] = i;
    }
    /* Fisher-Yates, so every permutation is reachable. */
    for (int i = count - 1; i > 0; --i) {
        int j = (int)(wasmos_test_next_random(&state) % (uint64_t)(i + 1));
        int swap = order[i];
        order[i] = order[j];
        order[j] = swap;
    }
    /* Written straight to fd 1 rather than printf'd, so there is no buffer to
     * lose: the run this seed matters most for is the one that dies before it
     * can print anything else. */
    wasmos_test_write_seed("test_shuffle: WASMOS_TEST_SEED=0x", seed);
    wasmos_test_watchdog()->seed = seed;
    __atomic_store_n(&wasmos_test_watchdog()->seeded, 1, __ATOMIC_RELEASE);
    return seed;
}

/** Repeat the seed next to a failure, so it is not only at the top of the log. */
static inline void wasmos_test_report_seed(uint64_t seed) {
    wasmos_test_write_seed("  replay this order with WASMOS_TEST_SEED=0x", seed);
}

/**
 * Run every void case in a seed-determined order. These report failures through
 * the suite's own counter, so there is nothing to stop on; the seed is returned
 * for the caller to repeat next to its summary when that counter is non-zero.
 *
 * A NULL `cases`, a non-positive `count`, or a `count` past
 * WASMOS_TEST_MAX_CASES runs nothing, complains on stdout and returns 0 -- which
 * is indistinguishable from a legitimate seed of 0, so a caller cannot detect
 * the rejection from the return value alone. The suite's own failure counter
 * stays at whatever it was, so a rejected list reports as a pass unless the
 * suite checks that its cases ran.
 */
static inline uint64_t wasmos_test_run_all_void(const wasmos_test_void_case_t* cases, int count) {
    int order[WASMOS_TEST_MAX_CASES];
    uint64_t seed;

    if (!cases || count <= 0 || count > WASMOS_TEST_MAX_CASES) {
        printf("test_shuffle: bad case list (%d cases)\n", count);
        return 0;
    }
    seed = wasmos_test_shuffle(order, count);
    for (int i = 0; i < count; ++i) {
        wasmos_test_case_begin(cases[order[i]].name);
        cases[order[i]].fn();
        wasmos_test_case_end();
    }
    return seed;
}

/**
 * Run every case in a seed-determined order, stopping at the first failure.
 * Returns 0 when all pass, 1 otherwise.
 *
 * Suitable as the whole body of main(). On failure it prints the case name and
 * its marker, repeats the seed, and lists the cases run so far in the order
 * taken -- the prefix that produced the failure. Cases after the failing one are
 * not run, so one run reports one failure. A NULL `cases`, a non-positive
 * `count`, or a `count` past WASMOS_TEST_MAX_CASES also returns 1, after
 * complaining on stdout and running nothing.
 */
static inline int wasmos_test_run_all(const wasmos_test_case_t* cases, int count) {
    int order[WASMOS_TEST_MAX_CASES];
    uint64_t seed;

    if (!cases || count <= 0 || count > WASMOS_TEST_MAX_CASES) {
        printf("test_shuffle: bad case list (%d cases)\n", count);
        return 1;
    }
    seed = wasmos_test_shuffle(order, count);

    for (int i = 0; i < count; ++i) {
        const wasmos_test_case_t* test = &cases[order[i]];
        wasmos_test_case_begin(test->name);
        int rc = test->fn();
        wasmos_test_case_end();
        if (rc != 0) {
            printf("FAIL %s (marker %d)\n", test->name, rc);
            wasmos_test_report_seed(seed);
            printf("  order was:");
            for (int j = 0; j <= i; ++j) {
                printf(" %s", cases[order[j]].name);
            }
            printf("\n");
            return 1;
        }
    }
    return 0;
}

#endif /* WASMOS_TEST_SHUFFLE_H */
