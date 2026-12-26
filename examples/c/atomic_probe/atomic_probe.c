/* atomic_probe - C11 <stdatomic.h> read-modify-write operations in a guest:
 * the WebAssembly threads proposal's atomic.rmw add/sub/and/or/xor/xchg and
 * cmpxchg opcodes (0xFE prefix) at 8, 16, 32 and 64 bits, which this module is
 * compiled to emit (-matomics, scripts/buildgen/toolchains.py). Each returns
 * the value the memory held before it, and is sequentially consistent.
 *
 *   atomic_probe               every operation at every width, each result
 *                              and the memory after it checked; prints
 *                              "[atomic-rmw] ok"
 *   atomic_probe misaligned    a 4-byte fetch-add at an address that is not
 *                              4-byte aligned, which must trap; reaching the
 *                              line after it is a failure and prints so
 *   atomic_probe peer          the BORROWER of a contention run: prints its
 *                              endpoint, maps the buffer the owner lends it
 *                              and runs the workload on it
 *   atomic_probe owner <ep>    the OWNER of a contention run: lends a buffer
 *                              to the peer at <ep>, runs the same workload on
 *                              it at the same time, and checks the totals
 *
 * In a contention run the two processes, on two CPUs of an SMP machine, update
 * the same words of one transfer buffer (docs/architecture/12, "CPU windows")
 * ROUNDS times each: atomic counters at four widths, a compare-exchange retry
 * loop, and plain counters behind spin locks built from exchange and
 * or/xor. No update may be lost, so every total is exactly twice the rounds;
 * a plain counter keeps its total only if taking and dropping its lock order
 * the plain accesses between them. The owner prints
 * "[atomic-rmw] contention ok" with the number of compare-exchanges that lost
 * to the other process and were retried.
 *
 * The only message is the owner's one-way MAP; the rest of the coordination
 * is in the shared buffer. Neither side sends and then waits for an answer. */
#include <stdatomic.h>
#include <stdint.h>

#include "stdio.h"
#include "stdlib.h"
#include "string.h"
#include "wasmos/api.h"
#include "wasmos/ipc.h"
#include "wasmos_driver_abi.h"

static int g_failed;

static void fail(int line, uint64_t got, uint64_t want) {
    printf("[atomic-rmw] FAILED at line %d: got %llx want %llx\n",
           line,
           (unsigned long long)got,
           (unsigned long long)want);
    g_failed = 1;
}

#define EXPECT(got, want)                                                                          \
    do {                                                                                           \
        uint64_t got_ = (uint64_t)(got);                                                           \
        uint64_t want_ = (uint64_t)(want);                                                         \
        if (got_ != want_) {                                                                       \
            fail(__LINE__, got_, want_);                                                           \
        }                                                                                          \
    } while (0)

/* The operands sit side by side with guard bytes between them: an operation of
 * the wrong width overwrites a neighbour. */
static struct {
    uint8_t guard0;
    _Atomic uint8_t u8;
    uint8_t guard1;
    uint8_t guard2;
    _Atomic uint16_t u16;
    uint16_t guard3;
    _Atomic uint32_t u32;
    uint32_t guard4;
    _Atomic uint64_t u64;
    uint64_t guard5;
} g_cells;

/* Read through a volatile so the compiler cannot fold the operands. */
static volatile uint64_t g_seed = 0x8123456789ABCDEFull;

static void check_guards(int line) {
    if (g_cells.guard0 != 0xA5u || g_cells.guard1 != 0x5Au || g_cells.guard2 != 0xC3u ||
        g_cells.guard3 != 0x3C3Cu || g_cells.guard4 != 0x0F0F0F0Fu ||
        g_cells.guard5 != 0xF0F0F0F0F0F0F0F0ull) {
        fail(line, 0, 0);
    }
}

/* Each operation of one width: the result is the old value, the memory holds
 * the new one, a narrow result wraps at its width. */
#define CHECK_WIDTH(cell, T)                                                                       \
    do {                                                                                           \
        const T all = (T) ~(T)0;                                                                   \
        const T seed = (T)g_seed;                                                                  \
        T expected;                                                                                \
        atomic_store(&g_cells.cell, seed);                                                         \
        EXPECT(atomic_load(&g_cells.cell), seed);                                                  \
        EXPECT(atomic_fetch_add(&g_cells.cell, (T)(all - 1u)), seed);                              \
        EXPECT(atomic_load(&g_cells.cell), (T)(seed + (T)(all - 1u)));                             \
        EXPECT(atomic_fetch_sub(&g_cells.cell, (T)(all - 1u)), (T)(seed + (T)(all - 1u)));         \
        EXPECT(atomic_load(&g_cells.cell), seed);                                                  \
        EXPECT(atomic_fetch_and(&g_cells.cell, (T)0x5A5A5A5A5A5A5A5Aull), seed);                   \
        EXPECT(atomic_load(&g_cells.cell), (T)(seed & (T)0x5A5A5A5A5A5A5A5Aull));                  \
        EXPECT(atomic_fetch_or(&g_cells.cell, (T)0x8001800180018001ull),                           \
               (T)(seed & (T)0x5A5A5A5A5A5A5A5Aull));                                              \
        EXPECT(atomic_fetch_xor(&g_cells.cell, all),                                               \
               (T)((seed & (T)0x5A5A5A5A5A5A5A5Aull) | (T)0x8001800180018001ull));                 \
        EXPECT(atomic_load(&g_cells.cell),                                                         \
               (T) ~(T)((seed & (T)0x5A5A5A5A5A5A5A5Aull) | (T)0x8001800180018001ull));            \
        atomic_store(&g_cells.cell, seed);                                                         \
        EXPECT(atomic_exchange(&g_cells.cell, (T)~seed), seed);                                    \
        EXPECT(atomic_load(&g_cells.cell), (T)~seed);                                              \
        expected = seed;                                                                           \
        EXPECT(atomic_compare_exchange_strong(&g_cells.cell, &expected, (T)1u), 0);                \
        EXPECT(expected, (T)~seed);                                                                \
        EXPECT(atomic_load(&g_cells.cell), (T)~seed);                                              \
        EXPECT(atomic_compare_exchange_strong(&g_cells.cell, &expected, (T)1u), 1);                \
        EXPECT(atomic_load(&g_cells.cell), 1u);                                                    \
        check_guards(__LINE__);                                                                    \
    } while (0)

static int run_checks(void) {
    g_cells.guard0 = 0xA5u;
    g_cells.guard1 = 0x5Au;
    g_cells.guard2 = 0xC3u;
    g_cells.guard3 = 0x3C3Cu;
    g_cells.guard4 = 0x0F0F0F0Fu;
    g_cells.guard5 = 0xF0F0F0F0F0F0F0F0ull;
    CHECK_WIDTH(u8, uint8_t);
    CHECK_WIDTH(u16, uint16_t);
    CHECK_WIDTH(u32, uint32_t);
    CHECK_WIDTH(u64, uint64_t);
    if (g_failed) {
        return 1;
    }
    printf("[atomic-rmw] ok\n");
    return 0;
}

static uint8_t g_bytes[16] __attribute__((aligned(8)));

static int run_misaligned(void) {
    _Atomic uint32_t* p = (_Atomic uint32_t*)(uintptr_t)((uintptr_t)g_bytes + 1u);
    uint32_t old = atomic_fetch_add(p, 1u);
    printf("[atomic-rmw] misaligned fetch-add did not trap (%u)\n", (unsigned)old);
    return 1;
}

/* ---------------------------------------------------------- contention */

/* The owner's one-way message: arg0 is the peer's borrow on the buffer. */
#define AR_MSG_MAP 0x7F10

#define ROUNDS 300000u
#define AR_BYTES 4096
/* How long either side waits for the other before giving up, in 1 ms sleeps:
 * generous, because an emulated SMP machine starts a process slowly. */
#define AR_WAIT_MS 60000
/* Reads between two sleeps of a wait. The wait spins rather than yields: a
 * thread that yielded is never stolen by an idle CPU (docs/architecture/07,
 * "Dequeue"), so a yielding side woken onto the other side's CPU would stay
 * there, and the two sides would take turns instead of running together. A
 * spinning side is preempted at the tick and is stolen like any ready thread. */
#define AR_WAIT_SPINS (1 << 20)

typedef struct {
    _Atomic uint32_t arrived; /* start barrier: each side adds 1, both wait for 2 */
    _Atomic uint32_t done;    /* each side adds 1 after its rounds */
    _Atomic uint64_t add64;
    _Atomic uint32_t sub32;
    _Atomic uint16_t add16;
    _Atomic uint8_t add8;
    _Atomic uint8_t or_lock; /* bit 0: taken by fetch_or, dropped by fetch_xor */
    _Atomic uint64_t cas64;
    _Atomic uint64_t cas_tries;
    _Atomic uint32_t xchg_lock; /* taken by exchange(1), dropped by store(0) */
    uint32_t pad;
    uint64_t plain_xchg; /* plain counter under xchg_lock */
    uint64_t plain_or;   /* plain counter under or_lock */
    /* Per side (0 owner, 1 peer): how many of the other side's add64 updates
     * landed while this side ran its rounds. Nonzero: the rounds overlapped. */
    _Atomic uint64_t interleaved[2];
} shared_t;

/* Waits until *word reaches `want`, sleeping 1 ms after every AR_WAIT_SPINS
 * reads. */
static int wait_for(_Atomic uint32_t* word, uint32_t want) {
    for (int32_t waited = 0; waited < AR_WAIT_MS; ++waited) {
        for (int32_t i = 0; i < AR_WAIT_SPINS; ++i) {
            if (atomic_load(word) >= want) {
                return 0;
            }
        }
        (void)wasmos_sched_sleep_ms(1);
    }
    return -1;
}

static void work(shared_t* s, uint32_t side) {
    atomic_fetch_add(&s->arrived, 1u);
    if (wait_for(&s->arrived, 2u) != 0) {
        printf("[atomic-rmw] the other side never arrived\n");
        return;
    }
    uint64_t first = atomic_load(&s->add64);
    for (uint32_t i = 0; i < ROUNDS; ++i) {
        atomic_fetch_add(&s->add64, 1u);
        atomic_fetch_sub(&s->sub32, 1u);
        atomic_fetch_add(&s->add16, 1u);
        atomic_fetch_add(&s->add8, 1u);

        uint64_t old = atomic_load(&s->cas64);
        do {
            atomic_fetch_add(&s->cas_tries, 1u);
        } while (!atomic_compare_exchange_strong(&s->cas64, &old, old + 1u));

        while (atomic_exchange(&s->xchg_lock, 1u) != 0u) {
        }
        s->plain_xchg++;
        atomic_store(&s->xchg_lock, 0u);

        while ((atomic_fetch_or(&s->or_lock, 1u) & 1u) != 0u) {
        }
        s->plain_or++;
        atomic_fetch_xor(&s->or_lock, 1u);
    }
    atomic_store(&s->interleaved[side], atomic_load(&s->add64) - first - ROUNDS);
    atomic_fetch_add(&s->done, 1u);
}

static int run_peer(void) {
    int32_t ep = wasmos_ipc_create_endpoint();
    if (ep < 0) {
        printf("[atomic-rmw] peer has no endpoint\n");
        return 1;
    }
    printf("[atomic-rmw] peer ep=%d\n", (int)ep);
    wasmos_ipc_message_t m;
    do {
        if (wasmos_ipc_recv_message(ep, &m) != 1) {
            printf("[atomic-rmw] peer receive failed\n");
            return 1;
        }
    } while (m.type != AR_MSG_MAP);
    int32_t off =
        wasmos_xfer_buffer_map_borrow(m.arg0, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE);
    if (off < 0) {
        printf("[atomic-rmw] peer map failed rc=%d\n", (int)off);
        return 1;
    }
    work(addr_cast(shared_t*, off), 1u);
    return 0;
}

static int run_owner(int32_t peer_ep) {
    int32_t ep = wasmos_ipc_create_endpoint();
    int32_t bid = wasmos_xfer_buffer_acquire(AR_BYTES);
    if (ep < 0 || bid <= 0) {
        printf("[atomic-rmw] owner setup failed ep=%d bid=%d\n", (int)ep, (int)bid);
        return 1;
    }
    int32_t off = wasmos_xfer_buffer_map(bid);
    if (off < 0) {
        printf("[atomic-rmw] owner map failed rc=%d\n", (int)off);
        return 1;
    }
    shared_t* s = addr_cast(shared_t*, off);
    memset(s, 0, sizeof(*s));
    int32_t borrow = wasmos_xfer_buffer_borrow(
        peer_ep, bid, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE);
    if (borrow <= 0 || wasmos_ipc_send(peer_ep, ep, AR_MSG_MAP, 0, borrow, 0, 0, 0) != 0) {
        printf("[atomic-rmw] owner could not lend the buffer rc=%d\n", (int)borrow);
        return 1;
    }
    work(s, 0u);
    if (wait_for(&s->done, 2u) != 0) {
        printf("[atomic-rmw] the peer never finished\n");
        return 1;
    }
    const uint64_t total = 2ull * ROUNDS;
    EXPECT(atomic_load(&s->add64), total);
    EXPECT(atomic_load(&s->sub32), (uint32_t)(0u - (uint32_t)total));
    EXPECT(atomic_load(&s->add16), (uint16_t)total);
    EXPECT(atomic_load(&s->add8), (uint8_t)total);
    EXPECT(atomic_load(&s->cas64), total);
    EXPECT(atomic_load(&s->xchg_lock), 0u);
    EXPECT(atomic_load(&s->or_lock), 0u);
    EXPECT(s->plain_xchg, total);
    EXPECT(s->plain_or, total);
    if (g_failed) {
        return 1;
    }
    printf("[atomic-rmw] contention ok rounds=%llu retries=%llu interleaved=%llu/%llu\n",
           (unsigned long long)total,
           (unsigned long long)(atomic_load(&s->cas_tries) - total),
           (unsigned long long)atomic_load(&s->interleaved[0]),
           (unsigned long long)atomic_load(&s->interleaved[1]));
    /* Releasing the buffer revokes the peer's window; the peer is finished. */
    (void)wasmos_xfer_buffer_release(bid);
    return 0;
}

int main(int argc, char** argv) {
    if (argc >= 2 && strcmp(argv[1], "misaligned") == 0) {
        return run_misaligned();
    }
    if (argc >= 2 && strcmp(argv[1], "peer") == 0) {
        return run_peer();
    }
    if (argc >= 3 && strcmp(argv[1], "owner") == 0) {
        return run_owner(atoi(argv[2]));
    }
    return run_checks();
}
