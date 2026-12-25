/* native_probe - a position-independent main module that calls
 * libnbprobe.wlp, a native-backed library (docs/architecture/
 * 41-dynamic-libraries.md, "Native-Backed Libraries"): the library's wasm
 * facade calls native code of the same package, which runs on fibers and
 * calls back into this module.
 *
 * Without an argument it prints one line per group of checks, each value
 * printed so a wrong one says which. `native_probe trap` traps inside a
 * callback, `native_probe overflow` overruns a fiber's stack: each ends the
 * process. `native_probe forge-free` frees a pointer the library's heap never
 * handed out and `native_probe forge-link` rewrites a free block's link to
 * an address outside linear memory: the heap refuses each by ending the
 * process. `native_probe dlopen` loads libnbprobej.wlp, the same library
 * packed without an AOT binary, while running.
 *
 * `native_probe ro-owner`, `native_probe ro-peer <owner-ep> <case>` and
 * `native_probe ro-check <owner-ep>` store into a read-only transfer-buffer
 * window through a library instance (docs/architecture/12, "Read-only
 * windows"); see run_ro_peer. */
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nbprobe.h"
#include "wasmos/api.h"
#include "wasmos/ipc.h"

static uint32_t g_compares;

static int32_t compare_ints(const void* a, const void* b) {
    int32_t x = *(const int32_t*)a;
    int32_t y = *(const int32_t*)b;
    ++g_compares;
    return (x > y) - (x < y);
}

static int32_t compare_trap(const void* a, const void* b) {
    (void)a;
    (void)b;
    __builtin_trap();
}

/* The callback of nb_reenter: calls the library again while the native frame
 * that called it is suspended. 1000 marks a refused call. */
static uint32_t visit(uint32_t depth) {
    uint32_t below = 0;
    if (depth == 0u) {
        return 0;
    }
    if (nb_reenter(depth - 1u, (wasmos_nlib_funcref_t)visit, &below) != WASMOS_NLIB_DONE) {
        return 1000u;
    }
    return below;
}

/* Prints "native_probe: add 5000000041 sort 1 calls 1 status 0": mixed-width
 * arguments and a 64-bit result; 64 values sorted by native code through 2016
 * comparisons in this module, each counted on both sides. */
static void check_calls(void) {
    int64_t sum = 0;
    int32_t values[64];
    uint32_t calls = 0;
    int sorted = 1;
    int32_t rc = nb_add(41, 5000000000ll, &sum);
    for (int i = 0; i < 64; ++i) {
        values[i] = 64 - i;
    }
    rc |= nb_sort(values, 64u, (wasmos_nlib_funcref_t)compare_ints, &calls);
    for (int i = 0; i < 64; ++i) {
        sorted &= values[i] == i + 1;
    }
    printf("native_probe: add %lld sort %d calls %d status %d\n",
           (long long)sum,
           sorted,
           calls == 2016u && g_compares == 2016u,
           (int)rc);
}

/* Prints "native_probe: reenter 4 exhausted 1 again 4": a recursion through
 * the library's four fibers; one level more is refused with NO_FIBER in the
 * innermost call, which the outer calls survive; the fibers are free again
 * afterwards. */
static void check_fibers(void) {
    uint32_t depth = 0;
    uint32_t over = 0;
    uint32_t again = 0;
    (void)nb_reenter(3u, (wasmos_nlib_funcref_t)visit, &depth);
    (void)nb_reenter(4u, (wasmos_nlib_funcref_t)visit, &over);
    (void)nb_reenter(3u, (wasmos_nlib_funcref_t)visit, &again);
    printf("native_probe: reenter %u exhausted %d again %u\n",
           (unsigned)depth,
           over == 1004u,
           (unsigned)again);
}

/* Prints "native_probe: deep 1 stack 0x...": native code used 384 KiB of
 * stack, more than the ring-3 stack wasm code runs on holds, at the printed
 * address. */
static void check_stack(void) {
    uint64_t where = 0;
    int32_t rc = nb_deep(384u * 1024u, &where);
    printf("native_probe: deep %d stack 0x%08x%08x\n",
           rc == WASMOS_NLIB_DONE && where != 0u,
           (unsigned)(where >> 32),
           (unsigned)where);
}

/* Prints "native_probe: fill 1 strlen 12 heap 1 big 1": native code wrote a
 * 1 MiB buffer this module allocated and never touched; read a string; and
 * allocated blocks this module reads, small ones and one larger than an
 * arena, and reuses a freed one. */
static void check_memory(void) {
    enum { BIG = 1024 * 1024 };
    uint8_t* big = malloc(BIG);
    uint32_t sum = 0;
    uint32_t expect = 0;
    uint32_t len = 0;
    void* blocks[8];
    void* large = NULL;
    void* reused = NULL;
    int heap = 1;
    int filled = big && nb_fill(big, BIG, 7u, &sum) == WASMOS_NLIB_DONE;
    for (uint32_t i = 0; filled && i < BIG; ++i) {
        expect += (uint8_t)(7u + i);
        filled = big[i] == (uint8_t)(7u + i);
    }
    (void)nb_strlen("native-probe", &len);
    for (int i = 0; i < 8; ++i) {
        blocks[i] = NULL;
        heap &= nb_alloc(1000u, &blocks[i]) == WASMOS_NLIB_DONE && blocks[i] != NULL;
        for (int j = 0; heap && j < 1000; ++j) {
            heap &= ((const uint8_t*)blocks[i])[j] == 0xA5u;
        }
        for (int k = 0; k < i; ++k) {
            heap &= blocks[k] != blocks[i];
        }
    }
    (void)nb_free(blocks[3]);
    heap &= nb_alloc(1000u, &reused) == WASMOS_NLIB_DONE && reused == blocks[3];
    int large_ok = nb_alloc(200000u, &large) == WASMOS_NLIB_DONE && large != NULL &&
                   ((const uint8_t*)large)[199999] == 0xA5u;
    printf("native_probe: fill %d strlen %u heap %d big %d\n",
           filled && sum == expect,
           (unsigned)len,
           heap,
           large_ok);
    free(big);
}

/* Prints "native_probe: dlopen add 7 sort 1": the library loaded while
 * running, its native payload bound at load. */
static int check_dlopen(void) {
    void* lib = dlopen("libnbprobej.wlp", RTLD_NOW);
    if (!lib) {
        const char* why = dlerror();
        printf("native_probe: dlopen: %s\n", why ? why : "(no error)");
        return 1;
    }
    int32_t (*add)(int32_t, int64_t, int64_t*) =
        (int32_t (*)(int32_t, int64_t, int64_t*))dlsym(lib, "nb_add");
    int32_t (*sort)(void*, uint32_t, wasmos_nlib_funcref_t, uint32_t*) =
        (int32_t (*)(void*, uint32_t, wasmos_nlib_funcref_t, uint32_t*))dlsym(lib, "nb_sort");
    if (!add || !sort) {
        printf("native_probe: dlsym failed\n");
        return 1;
    }
    int64_t sum = 0;
    int32_t values[4] = {4, 3, 2, 1};
    uint32_t calls = 0;
    (void)add(3, 4, &sum);
    (void)sort(values, 4u, (wasmos_nlib_funcref_t)compare_ints, &calls);
    printf("native_probe: dlopen add %lld sort %d\n",
           (long long)sum,
           values[0] == 1 && values[1] == 2 && values[2] == 3 && values[3] == 4 && calls == 6u);
    return 0;
}

/* ------------------------------------------------ read-only windows (#1054)
 *
 * A read-only window is read-only to every instance of the link set: the
 * library instances' views of linear memory carry the access of the main
 * module's, so a store into the window from native code of a native-backed
 * library (nb_fill, through the facade's view) or from wasm code of a library
 * instance (snprintf, in libc.wlp) ends the process, as a store from this
 * module does.
 *
 * Three processes play it, all of them this app, started by the harness:
 *   ro-owner              owns one buffer per peer, filled with RO_FILL and a
 *                         final NUL, and lends it READ to the peer that asks;
 *   ro-peer <ep> <case>   asks the owner for a borrow, maps it read-only and
 *                         stores into it through a library instance;
 *   ro-check <ep>         has the owner compare its buffer with what it wrote,
 *                         once the harness has seen the peer end.
 * Every message is one-way; nobody waits for an answer to a send. */

#define RO_MSG_HELLO 0x7F10 /* peer -> owner: lend me a buffer */
#define RO_MSG_MAP 0x7F11   /* owner -> peer: arg0 borrow id */
#define RO_MSG_CHECK 0x7F12 /* checker -> owner: compare the buffer */
/* Fourteen pages: the stores aim at the last one, which no library instance's
 * view reaches before it is asked to, and the window then ends at least one
 * page below the 64 KiB boundary the formal memory size is rounded up to, so
 * the page after it is ordinary linear memory. */
#define RO_PAGE 4096u
#define RO_BYTES (14 * 4096)
#define RO_FILL 0xE5u
#define RO_SEED 7u

static void ro_fill_expected(uint8_t* bytes) {
    memset(bytes, (int)RO_FILL, RO_BYTES);
    bytes[RO_BYTES - 1] = 0;
}

static uint8_t g_ro_bytes[RO_BYTES];

static int run_ro_owner(void) {
    int32_t ep = wasmos_ipc_create_endpoint();
    int32_t bid = 0;
    if (ep < 0) {
        printf("[nb-ro] owner has no endpoint\n");
        return 1;
    }
    printf("[nb-ro] owner ep=%d\n", (int)ep);
    for (;;) {
        wasmos_ipc_message_t m;
        if (wasmos_ipc_recv_message(ep, &m) != 1) {
            printf("[nb-ro] owner receive failed\n");
            return 1;
        }
        if (m.type == RO_MSG_HELLO) {
            if (bid > 0) {
                (void)wasmos_xfer_buffer_release(bid);
            }
            bid = wasmos_xfer_buffer_acquire(RO_BYTES);
            ro_fill_expected(g_ro_bytes);
            int32_t borrow =
                bid > 0 && wasmos_xfer_buffer_write(bid, g_ro_bytes, RO_BYTES, 0) == 0
                    ? wasmos_xfer_buffer_borrow(m.source, bid, WASMOS_BUFFER_GRANT_READ)
                    : -1;
            if (borrow <= 0) {
                printf("[nb-ro] owner could not lend a buffer rc=%d\n", (int)borrow);
                continue;
            }
            (void)wasmos_ipc_send(m.source, ep, RO_MSG_MAP, 0, borrow, 0, 0, 0);
        } else if (m.type == RO_MSG_CHECK && bid > 0) {
            static uint8_t expected[RO_BYTES];
            ro_fill_expected(expected);
            (void)wasmos_xfer_buffer_read(bid, g_ro_bytes, RO_BYTES, 0);
            int32_t at = -1;
            for (int32_t i = 0; i < RO_BYTES && at < 0; ++i) {
                if (g_ro_bytes[i] != expected[i]) {
                    at = i;
                }
            }
            if (at < 0) {
                printf("[nb-ro] owner bytes intact\n");
            } else {
                printf(
                    "[nb-ro] owner bytes CHANGED at %d: %02x\n", (int)at, (unsigned)g_ro_bytes[at]);
            }
        }
    }
}

static int run_ro_check(int32_t owner_ep) {
    int32_t ep = wasmos_ipc_create_endpoint();
    if (ep < 0 || wasmos_ipc_send(owner_ep, ep, RO_MSG_CHECK, 0, 0, 0, 0, 0) != 0) {
        printf("[nb-ro] check could not reach the owner\n");
        return 1;
    }
    return 0;
}

/* A store through a library instance: `native` writes `len` bytes at `p` from
 * the native payload (nb_fill), otherwise libc.wlp's snprintf writes a short
 * string there. Returns 1 when the bytes arrived, as this module reads them. */
static int ro_lib_store(uint8_t* p, uint32_t len, int native) {
    if (native) {
        uint32_t sum = 0;
        if (nb_fill(p, len, RO_SEED, &sum) != WASMOS_NLIB_DONE) {
            return 0;
        }
        volatile const uint8_t* seen = p;
        return seen[0] == (uint8_t)RO_SEED && seen[len - 1u] == (uint8_t)(RO_SEED + len - 1u);
    }
    snprintf((char*)p, 16, "stored %d", 7);
    volatile const char* seen = (const char*)p;
    return seen[0] == 's' && seen[7] == '7';
}

/* Maps a buffer this process owns, has the library store into the window, and
 * unmaps it: the library instance's view has then reached the window's pages,
 * which become ordinary linear memory again. Returns the window's offset, or
 * a negative code. */
static int32_t ro_reach_first(int native) {
    int32_t own = wasmos_xfer_buffer_acquire(RO_BYTES);
    int32_t off = own > 0 ? wasmos_xfer_buffer_map(own) : -1;
    if (off < 0) {
        return off;
    }
    int stored = ro_lib_store((uint8_t*)(uintptr_t)off + RO_BYTES - RO_PAGE, RO_PAGE, native);
    (void)wasmos_xfer_buffer_unmap(own);
    (void)wasmos_xfer_buffer_release(own);
    return stored ? off : -1;
}

/* The cases, each ending in a store into the read-only window's last page
 * that must end the process:
 *   native-after   the window is placed, then nb_fill extends the facade's
 *                  view over the page and stores;
 *   native-before  the facade's view reached the window's pages before the
 *                  window was placed there (an owner window, stored into and
 *                  unmapped);
 *   wasm-after, wasm-before   the same, storing from libc.wlp's snprintf;
 *   cycle          the facade reads the window (nb_strlen), the window is
 *                  unmapped and the facade and libc.wlp store into the
 *                  ordinary memory it leaves, the window is placed again at
 *                  the same offset, the facade stores into the page after it
 *                  (ordinary memory), and then a store that starts at the
 *                  window's last page and runs on into the page after it;
 *   two-windows    a second window, a buffer of this process's own mapped
 *                  writable, is placed next to the read-only one, the facade
 *                  reads the one and libc.wlp and the facade store into the
 *                  other, which is then unmapped: detaching it leaves the
 *                  read-only window read-only in every view.
 * Regression: #1054 */
static int run_ro_peer(int32_t owner_ep, const char* which) {
    int native = strncmp(which, "native", 6) == 0;
    int before = strcmp(which, "native-before") == 0 || strcmp(which, "wasm-before") == 0;
    int cycle = strcmp(which, "cycle") == 0;
    int two = strcmp(which, "two-windows") == 0;
    int32_t ep = wasmos_ipc_create_endpoint();
    int32_t first = -1;
    wasmos_ipc_message_t m;
    if (ep < 0) {
        printf("[nb-ro] peer has no endpoint\n");
        return 1;
    }
    if (before) {
        first = ro_reach_first(native);
    }
    if (before && first < 0) {
        printf(
            "[nb-ro] %s: the library did not reach a writable window rc=%d\n", which, (int)first);
        return 1;
    }
    if (wasmos_ipc_send(owner_ep, ep, RO_MSG_HELLO, 0, 0, 0, 0, 0) != 0 ||
        wasmos_ipc_recv_message(ep, &m) != 1 || m.type != RO_MSG_MAP) {
        printf("[nb-ro] %s: no borrow from the owner\n", which);
        return 1;
    }
    int32_t borrow = m.arg0;
    int32_t off = wasmos_xfer_buffer_map_borrow(borrow, WASMOS_BUFFER_GRANT_READ);
    if (off < 0) {
        printf("[nb-ro] %s: map failed rc=%d\n", which, (int)off);
        return 1;
    }
    uint8_t* window = (uint8_t*)(uintptr_t)off;
    uint8_t* last = window + RO_BYTES - RO_PAGE;
    /* The harness finds this process's fault line by pid and checks that the
     * faulting address lies in the window. */
    printf("[nb-ro] %s: pid %d window %d\n", which, (int)wasmos_sched_current_pid(), (int)off);
    if (before) {
        printf("[nb-ro] %s: placed where the library reached %d\n", which, off == first);
    }
    if (cycle) {
        uint32_t len = 0;
        int read = nb_strlen((const char*)window, &len) == WASMOS_NLIB_DONE && len == RO_BYTES - 1u;
        (void)wasmos_xfer_buffer_unmap_borrow(borrow);
        int native_ok = ro_lib_store(window, RO_BYTES, 1);
        int wasm_ok = ro_lib_store(last, RO_PAGE, 0);
        int32_t again = wasmos_xfer_buffer_map_borrow(borrow, WASMOS_BUFFER_GRANT_READ);
        int shows = again == off && window[0] == RO_FILL && window[RO_BYTES - 1] == 0;
        int after_ok = shows && ro_lib_store(window + RO_BYTES, RO_PAGE, 1);
        printf("[nb-ro] cycle: read %d unmapped native %d wasm %d again %d next page %d\n",
               read,
               native_ok,
               wasm_ok,
               shows,
               after_ok);
        printf("[nb-ro] cycle: storing\n");
        (void)ro_lib_store(last, 2u * RO_PAGE, 1);
        printf("[nb-ro] cycle: store DID NOT TRAP\n");
        return 1;
    }
    if (two) {
        int32_t own = wasmos_xfer_buffer_acquire(RO_BYTES);
        int32_t other = own > 0 ? wasmos_xfer_buffer_map(own) : own;
        uint8_t* other_last = (uint8_t*)(uintptr_t)other + RO_BYTES - RO_PAGE;
        uint32_t len = 0;
        int read = nb_strlen((const char*)window, &len) == WASMOS_NLIB_DONE && len == RO_BYTES - 1u;
        int native_ok = other >= 0 && ro_lib_store(other_last, RO_PAGE, 1);
        int wasm_ok = other >= 0 && ro_lib_store(other_last, RO_PAGE, 0);
        int unmapped = other >= 0 && wasmos_xfer_buffer_unmap(own) == 0;
        printf("[nb-ro] two-windows: read %d other native %d wasm %d unmapped %d\n",
               read,
               native_ok,
               wasm_ok,
               unmapped);
        native = 1;
    }
    printf("[nb-ro] %s: storing\n", which);
    (void)ro_lib_store(last, RO_PAGE, native);
    printf("[nb-ro] %s: store DID NOT TRAP\n", which);
    return 1;
}

int main(int argc, char** argv) {
    if (argc > 1 && strcmp(argv[1], "ro-owner") == 0) {
        return run_ro_owner();
    }
    if (argc > 3 && strcmp(argv[1], "ro-peer") == 0) {
        return run_ro_peer((int32_t)strtol(argv[2], NULL, 10), argv[3]);
    }
    if (argc > 2 && strcmp(argv[1], "ro-check") == 0) {
        return run_ro_check((int32_t)strtol(argv[2], NULL, 10));
    }
    if (argc > 1 && strcmp(argv[1], "trap") == 0) {
        int32_t values[2] = {2, 1};
        printf("native_probe: trapping in a callback\n");
        (void)nb_sort(values, 2u, (wasmos_nlib_funcref_t)compare_trap, NULL);
        printf("native_probe: survived the trap\n");
        return 1;
    }
    if (argc > 1 && strcmp(argv[1], "overflow") == 0) {
        printf("native_probe: overflowing a fiber stack\n");
        (void)nb_overflow(NULL);
        printf("native_probe: survived the overflow\n");
        return 1;
    }
    if (argc > 1 && strcmp(argv[1], "dlopen") == 0) {
        return check_dlopen();
    }
    if (argc > 1 && strcmp(argv[1], "forge-free") == 0) {
        /* A pointer the library's heap never handed out: its header would lie
         * below the facade's linear memory. */
        printf("native_probe: freeing a forged block\n");
        (void)nb_free((void*)(uintptr_t)8u);
        printf("native_probe: survived the forged block\n");
        return 1;
    }
    if (argc > 1 && strcmp(argv[1], "forge-link") == 0) {
        /* A free block's list link, the first word of its payload, rewritten
         * to the ring-3 stack wasm code runs on (WARP_R3_STACK_BASE): the next
         * allocation of its size takes the block off its list and must not
         * follow the link. */
        void* a = NULL;
        void* b = NULL;
        void* c = NULL;
        printf("native_probe: following a forged link\n");
        (void)nb_alloc(64u, &a);
        (void)nb_alloc(64u, &b);
        (void)nb_free(a);
        if (a) {
            *(volatile uint64_t*)a = 0xA080002000ull;
        }
        (void)nb_alloc(64u, &c);
        printf("native_probe: survived the forged link\n");
        return 1;
    }
    check_calls();
    check_fibers();
    check_stack();
    check_memory();
    return 0;
}
